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
 * locator_sr.c : Transaction object locator (at server)
 */

#ident "$Id$"

#include "config.h"

#include <algorithm>
#include <utility>
#include <type_traits>

#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <assert.h>
#include <limits.h>
#include <cstring>		// for std::memcpy

#include "locator_sr.h"
#include "replication_key.h"
#include "replication.h"

#include "boot_sr.h"
#include "btree_load.h"
#include "critical_section.h"
#include "dbtype.h"
#if defined(DMALLOC)
#include "dmalloc.h"
#endif /* DMALLOC */
#include "error_manager.h"
#include "fetch.h"
#include "filter_pred_cache.h"
#include "heap_file.h"
#include "heap_oos.hpp"
#include "heap_pending_record.hpp"
#include "internal_lob_file.hpp"
#include "internal_lob_marker.h"
#include "oos_file.hpp"
#include "list_file.h"
#include "qfile_tuple_layout.h"
#include "log_lsa.hpp"
#include "writeset.hpp"
#include "writeset_trace.hpp"
#include "lock_manager.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "object_representation_sr.h"
#include "query_executor.h"
#include "query_manager.h"
#include "query_reevaluation.hpp"
#include "session.h"
#if defined(ENABLE_SYSTEMTAP)
#include "probes.h"
#endif /* ENABLE_SYSTEMTAP */
#include "record_descriptor.hpp"
#include "serial.h"
#include "fault_injection.h"
#include "slotted_page.h"
#include "system_parameter.h"
#include "xasl_cache.h"
#include "xasl_predicate.hpp"
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
#include "transaction_transient.hpp"
#include "xserver_interface.h"
#include "catalog_class.h"
#include "es_posix.h"
#include <optional>

#include "alloc_error.hpp"
#include "memory_segment.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static const int LOCATOR_GUESS_NUM_NESTED_REFERENCES = 100;
#define LOCATOR_GUESS_HT_SIZE    LOCATOR_GUESS_NUM_NESTED_REFERENCES * 2

#define CLASSNAME_CACHE_SIZE            1024

/* flag for INSERT/UPDATE/DELETE statement */
typedef enum
{
  FOR_INSERT_OR_DELETE,		/* It is an delete or insert statement, not update statement */
  FOR_MOVE			/* It is an update statement on partitioned table, move a record from one partition to
				 * another */
} LOCATOR_INDEX_ACTION_FLAG;

typedef struct locator_classname_action LOCATOR_CLASSNAME_ACTION;
struct locator_classname_action
{
  LC_FIND_CLASSNAME action;	/* The transient operation, delete or reserve name */
  OID oid;			/* The class identifier of classname */
  LOG_LSA savep_lsa;		/* A top action LSA address (likely a savepoint) for return NULL is for current */
  LOCATOR_CLASSNAME_ACTION *prev;	/* To previous top action */
};

typedef struct locator_classname_entry LOCATOR_CLASSNAME_ENTRY;
struct locator_classname_entry
{
  char *e_name;			/* Name of the class */
  int e_tran_index;		/* Transaction of entry */
  LOCATOR_CLASSNAME_ACTION e_current;	/* The most current action */
};

typedef struct locator_return_nxobj LOCATOR_RETURN_NXOBJ;
struct locator_return_nxobj
{				/* Location of next object to return in communication (fetch) area */
  LC_COPYAREA *comm_area;	/* Communication area where objects are returned and described */
  LC_COPYAREA_MANYOBJS *mobjs;	/* Location in the communication area where all objects to be returned are described. */
  LC_COPYAREA_ONEOBJ *obj;	/* Location in the communication area where the next object to return is described. */
  HEAP_SCANCACHE *ptr_scancache;	/* Scan cache used for fetching purposes */
  HEAP_SCANCACHE area_scancache;	/* Scan cache used for fetching purposes */
  RECDES recdes;		/* Location in the communication area where the content of the next object to return is
				 * placed. */
  int area_offset;		/* Relative offset to recdes->data in the communication area */
};

/* children of one parent key, held between reading and acting on them: a list file of the current query, or memory */
typedef struct locator_kept_children LOCATOR_KEPT_CHILDREN;
struct locator_kept_children
{
  int n_held;
  QFILE_LIST_ID *list;
  QFILE_LIST_SCAN_ID scan;
  bool scan_open;
  OID *mem;
  int mem_cap;
  int read_pos;
  int n_read;			/* returned by locator_kept_read () since the last rewind */
  int mem_limit;		/* held in memory up to this many, then in a list file; 0 for the list file at once */
  bool no_child;		/* phase 1 found no entry of a restrict check's key that could be a child */
  bool fails_on_child;		/* a restrict check no action precedes: any committed child fails the statement */
  LOCK child_mode;		/* the lock asked for on a child, for wait diagnostics: X to act on it, S to check it */
  BTREE_FK_SEEN *inserts;	/* the entries phase 1 found being inserted, sorted by OID */
  int n_inserts;
  int inserts_cap;
};

/* what phase 3 met on a gathered child instead of locking it: a busy lock, or a last version whose writer has not
 * ended */
typedef struct locator_child_conflict LOCATOR_CHILD_CONFLICT;
struct locator_child_conflict
{
  OID oid;			/* the child whose lock is busy, or a NULL OID */
  LK_STAMP_SEEN writer;		/* the writer to wait for, or an owner MVCCID_NULL */
};

/* phase 3 restarts of one key before it waits holding its children, as without restarts: it bounds the passes over
 * the key while other writers keep taking its children */
#define LOCATOR_CHILD_RESTART_MAX 8

/* the snapshot of a restrict check's scan in phase 1 (locator_satisfies_restrict_entry ()) */
typedef struct locator_restrict_snapshot LOCATOR_RESTRICT_SNAPSHOT;
struct locator_restrict_snapshot
{
  MVCC_SNAPSHOT snapshot;	/* first, so that the snapshot function finds the rest */
  bool committed_child;
  MVCCID *inserters;		/* at the position of each OID the current scan step saved: its active inserter, or
				 * MVCCID_NULL */
  const int *n_saved;		/* how many OIDs the scan step has saved: the position of the next one */
  int inserters_cap;
};

bool locator_Dont_check_foreign_key = false;

static MHT_TABLE *locator_Mht_classnames = NULL;

static const HFID NULL_HFID = { {-1, -1}, -1 };

/* Pseudo pageid used to generate pseudo OID for reserved class names. */
static const INT32 locator_Pseudo_pageid_first = -2;
static const INT32 locator_Pseudo_pageid_last = -0x7FFF;
static INT32 locator_Pseudo_pageid_crt = -2;

static int locator_permoid_class_name (THREAD_ENTRY * thread_p, const char *classname, const OID * class_oid);
static int locator_defence_drop_class_name_entry (const void *name, void *ent, void *args);
static int locator_force_drop_class_name_entry (const void *name, void *ent, void *args);
static int locator_drop_class_name_entry (THREAD_ENTRY * thread_p, const char *classname, LOG_LSA * savep_lsa);
static int locator_savepoint_class_name_entry (const char *classname, LOG_LSA * savep_lsa);
static int locator_print_class_name (THREAD_ENTRY * thread_p, FILE * outfp, const void *key, void *ent, void *args);
static int locator_check_class_on_heap (const void *name, void *ent, void *args);
static SCAN_CODE locator_lock_and_return_object (THREAD_ENTRY * thread_p, LOCATOR_RETURN_NXOBJ * assign,
						 OID * class_oid, OID * oid, int chn, LOCK lock_mode,
						 SCAN_OPERATION_TYPE op_type);
static DISK_ISVALID locator_get_heap_page_class (THREAD_ENTRY * thread_p, const VPID * vpid, OID * class_oid);
static DISK_ISVALID locator_check_page_of_class (THREAD_ENTRY * thread_p, const VPID * vpid, const OID * class_oid);
static DISK_ISVALID locator_check_client_oid (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid_hint);
static int locator_fetch_object (THREAD_ENTRY * thread_p, OID * oid, int chn, LOCK lock,
				 LC_FETCH_VERSION_TYPE fetch_version_type,
				 LC_FETCH_VERSION_TYPE initial_fetch_version_type, OID * class_oid, int class_chn,
				 int prefetching, LC_COPYAREA ** fetch_area);
static int locator_find_lockset_missing_class_oids (THREAD_ENTRY * thread_p, LC_LOCKSET * lockset);
static SCAN_CODE locator_return_object_assign (THREAD_ENTRY * thread_p, LOCATOR_RETURN_NXOBJ * assign, OID * class_oid,
					       OID * oid, int chn, int guess_chn, SCAN_CODE scan, int tran_index);
static int locator_copyarea_length_for_one_object (int record_length);
static LC_LOCKSET *locator_all_reference_lockset (THREAD_ENTRY * thread_p, OID * oid, int prune_level, LOCK inst_lock,
						  LOCK class_lock, bool quit_on_errors);
static bool locator_notify_decache (const OID * class_oid, const OID * oid, void *notify_area);
static int locator_guess_sub_classes (THREAD_ENTRY * thread_p, LC_LOCKHINT ** lockhint_subclasses);
static int locator_repl_prepare_force (THREAD_ENTRY * thread_p, LC_COPYAREA_ONEOBJ * obj, RECDES * old_recdes,
				       RECDES * recdes, DB_VALUE * key_value, HEAP_SCANCACHE * force_scancache,
				       BTID * rkey_btid, REPR_ID repr_id);
static int locator_repl_get_payload (LC_COPYAREA * area, LC_COPYAREA_ONEOBJ * obj, const char **key, int *key_length,
				     const char **metadata, int *metadata_length, RECDES * recdes);
static int locator_repl_check_metadata (THREAD_ENTRY * thread_p, const OID * class_oid, const DB_VALUE * key_value,
					const char *metadata, int metadata_length, BTID * btid, REPR_ID * repr_id);
static int locator_repl_check_layout (THREAD_ENTRY * thread_p, const OID * class_oid, const DB_VALUE * key_value,
				      const OR_CLASSREP * representation, const char *master_digest);
static int locator_repl_report_mismatch (THREAD_ENTRY * thread_p, const char *what, const OID * class_oid,
					 const DB_VALUE * key_value, const char *master_text, const char *local_text);
static int locator_repl_get_prior_value (DB_VALUE * prior_value, RECDES * recdes);
static void locator_repl_add_error_to_copyarea (LC_COPYAREA ** copy_area, RECDES * recdes, LC_COPYAREA_ONEOBJ * obj,
						DB_VALUE * key_value, int err_code, const char *err_msg);

/* *INDENT-OFF* */
static int locator_update_force (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid, OID * oid, RECDES * ikdrecdes,
				 RECDES * recdes, int has_index, ATTR_ID * att_id, int n_att_id, int op_type,
				 HEAP_SCANCACHE * scan_cache, int *force_count, bool not_check_fk,
				 REPL_INFO_TYPE repl_info_type, int pruning_type, PRUNING_CONTEXT * pcontext,
				 MVCC_REEV_DATA * mvcc_reev_data, UPDATE_INPLACE_STYLE force_in_place,
				 LOCATOR_LOCK_POLICY lock_policy, bool from_copyarea, heap_pending_record *pending = nullptr,
                                 bool from_workspace = false);
static int locator_move_record (THREAD_ENTRY * thread_p, HFID * old_hfid, OID * old_class_oid, OID * obj_oid,
				OID * new_class_oid, HFID * new_class_hfid, RECDES * recdes,
				HEAP_SCANCACHE * scan_cache, int op_type, int has_index, int *force_count,
				PRUNING_CONTEXT * context, MVCC_REEV_DATA * mvcc_reev_data, LOCATOR_LOCK_POLICY lock_policy,
				bool from_copyarea, heap_pending_record *pending = nullptr,
                                bool from_workspace = false);
/* *INDENT-ON* */

static int locator_delete_force_for_moving (THREAD_ENTRY * thread_p, HFID * hfid, OID * oid, int has_index, int op_type,
					    HEAP_SCANCACHE * scan_cache, int *force_count,
					    MVCC_REEV_DATA * mvcc_reev_data, OID * new_obj_oid, OID * partition_oid,
					    LOCATOR_LOCK_POLICY lock_policy);
static int locator_delete_force_internal (THREAD_ENTRY * thread_p, HFID * hfid, OID * oid, int has_index, int op_type,
					  HEAP_SCANCACHE * scan_cache, int *force_count,
					  MVCC_REEV_DATA * mvcc_reev_data, LOCATOR_INDEX_ACTION_FLAG idx_action_flag,
					  OID * new_obj_oid, OID * partition_oid, LOCATOR_LOCK_POLICY lock_policy);
static int locator_force_for_multi_update (THREAD_ENTRY * thread_p, LC_COPYAREA * force_area);
static int locator_resolve_internal_lob_dml_slots (THREAD_ENTRY * thread_p, const OID * class_oid,
						   const OID * inst_oid, RECDES * source_recdes, bool is_update,
						   bool from_client, RECDES * resolved_recdes,
						   LC_COPYAREA ** resolved_area,
						   const heap_pending_record * pending = NULL);

#if defined(ENABLE_UNUSED_FUNCTION)
static void locator_increase_catalog_count (THREAD_ENTRY * thread_p, OID * cls_oid);
static void locator_decrease_catalog_count (THREAD_ENTRY * thread_p, OID * cls_oid);
#endif

static int locator_add_or_remove_index_for_moving (THREAD_ENTRY * thread_p, RECDES * recdes, OID * inst_oid,
						   OID * class_oid, int is_insert, int op_type,
						   HEAP_SCANCACHE * scan_cache, bool datayn, bool need_replication,
						   HFID * hfid, FUNC_PRED_UNPACK_INFO * func_preds, bool has_BU_lock);
static int locator_add_or_remove_index_internal (THREAD_ENTRY * thread_p, RECDES * recdes, OID * inst_oid,
						 OID * class_oid, int is_insert, int op_type,
						 HEAP_SCANCACHE * scan_cache, bool datayn, bool replyn, HFID * hfid,
						 FUNC_PRED_UNPACK_INFO * func_preds,
						 LOCATOR_INDEX_ACTION_FLAG idx_action_flag, bool has_BU_lock);
static bool locator_index_has_attr (OR_INDEX * index, ATTR_ID * att_id, int n_att_id);
static bool locator_update_may_change_index (OR_CLASSREP * classrep, ATTR_ID * att_id, int n_att_id);
static int locator_find_replication_key_index (THREAD_ENTRY * thread_p, const OID * class_oid, OR_CLASSREP * classrep,
					       const REPL_INFO * repl_info, int *rk_index);
static int locator_repl_log_update (THREAD_ENTRY * thread_p, OID * class_oid, OID * oid, RECDES * old_recdes,
				    RECDES * new_recdes, HEAP_CACHE_ATTRINFO * old_attrinfo,
				    HEAP_CACHE_ATTRINFO * new_attrinfo, int rk_index, DB_VALUE * old_key,
				    REPL_INFO * repl_info);
static int locator_check_foreign_key (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid, OID * inst_oid,
				      RECDES * recdes, RECDES * new_recdes, bool * is_cached, LC_COPYAREA ** copyarea,
				      ATTR_ID * att_id, int n_att_id);
static int locator_check_primary_key_delete (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key);
static int locator_check_primary_key_update (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key,
					     const OID * upd_oid, RECDES * upd_recdes);
static MVCC_SATISFIES_SNAPSHOT_RESULT locator_satisfies_child_of_locked_parent (THREAD_ENTRY * thread_p,
										MVCC_REC_HEADER * rec_header,
										MVCC_SNAPSHOT * snapshot);
static MVCCID locator_header_writer (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * header);
static int locator_wait_out_child_writer (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, LOCK mode,
					  MVCCID inserter);
static MVCC_SATISFIES_SNAPSHOT_RESULT locator_satisfies_child_being_written (THREAD_ENTRY * thread_p,
									     MVCC_REC_HEADER * rec_header,
									     MVCC_SNAPSHOT * snapshot);
static int locator_child_still_refers (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info, BTID * fk_btid,
				       OID * oid, RECDES * recdes, DB_VALUE * parent_key, bool * refers);
static int locator_lock_gathered_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
					HEAP_SCANCACHE * scan_cache, bool * gone);
static int locator_gathered_child_read_result (SCAN_CODE scan, const OID * oid, bool * gone);
static void locator_child_conflict_clear (LOCATOR_CHILD_CONFLICT * conflict);
static bool locator_child_conflict_is_set (const LOCATOR_CHILD_CONFLICT * conflict);
static int locator_read_taken_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
				     HEAP_SCANCACHE * scan_cache, bool * gone, LOCATOR_CHILD_CONFLICT * conflict);
static int locator_try_lock_gathered_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
					    HEAP_SCANCACHE * scan_cache, bool * gone,
					    LOCATOR_CHILD_CONFLICT * conflict);
static int locator_keep_referring_children (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref,
					    HEAP_CACHE_ATTRINFO * fk_attr_info, DB_VALUE * parent_key, RECDES * recdes,
					    HEAP_SCANCACHE * scan_cache, const LOCATOR_KEPT_CHILDREN * gathered,
					    OID * oids, int n_oids, int *n_kept, LOCATOR_CHILD_CONFLICT * conflict,
					    bool may_wait);
static int locator_wait_out_child_conflict (THREAD_ENTRY * thread_p, OR_INDEX * index,
					    LOCATOR_KEPT_CHILDREN * collected, int fk_i, OID * class_oid,
					    LOCATOR_KEPT_CHILDREN * kept, BTREE_ISCAN_OID_LIST * batch, int n_batch,
					    LOCATOR_CHILD_CONFLICT * conflict, int *n_restart);
static void locator_log_child_restarts (const OR_FOREIGN_KEY * fkref, int n_restart);
static void locator_kept_rewind (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept);
static void locator_collected_free (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * collected, int n_fk);
static MVCC_SATISFIES_SNAPSHOT_RESULT locator_satisfies_restrict_entry (THREAD_ENTRY * thread_p,
									MVCC_REC_HEADER * rec_header,
									MVCC_SNAPSHOT * snapshot);
static int locator_scan_fk_key (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref, DB_VALUE * key,
				LOCATOR_RESTRICT_SNAPSHOT * rs, bool lock_class, BTREE_ISCAN_OID_LIST * oid_list,
				LOCATOR_KEPT_CHILDREN * into);
static MVCCID locator_gathered_inserter (const LOCATOR_KEPT_CHILDREN * kept, const OID * oid);
static int locator_check_restrict_in_place (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref, DB_VALUE * key,
					    LOCATOR_KEPT_CHILDREN * seen_list, OID * found_oid);
static int locator_collect_children_of_key (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key,
					    bool on_update, LOCATOR_KEPT_CHILDREN ** collected_p, int *n_fk_p,
					    int *fails_fk_p);
static int locator_wait_out_collected_writers (THREAD_ENTRY * thread_p, OR_INDEX * index,
					       LOCATOR_KEPT_CHILDREN * collected, int from_fk_i, int *fails_fk_p);
static int locator_is_committed_child (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, MVCCID inserter,
				       bool * committed);
static void locator_kept_init (LOCATOR_KEPT_CHILDREN * kept);
static void locator_kept_clear (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept);
static int locator_kept_add (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept, const OID * oids, int n);
static int locator_kept_read (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept, OID * oids, int capacity, int *n);
#if defined(ENABLE_UNUSED_FUNCTION)
static TP_DOMAIN *locator_make_midxkey_domain (OR_INDEX * index);
#endif
static DISK_ISVALID locator_check_unique_btree_entries (THREAD_ENTRY * thread_p, BTID * btid, OID * cls_oid,
							RECDES * classrec, ATTR_ID * attr_ids, const char *btname,
							bool repair);
static int locator_eval_filter_predicate (THREAD_ENTRY * thread_p, BTID * btid, OR_PREDICATE * or_pred, OID * class_oid,
					  OID ** inst_oids, int num_insts, RECDES ** recs, DB_LOGICAL * results);
static bool locator_was_index_already_applied (HEAP_CACHE_ATTRINFO * index_attrinfo, BTID * btid, int pos);
static LC_FIND_CLASSNAME xlocator_reserve_class_name (THREAD_ENTRY * thread_p, const char *classname, OID * class_oid);

static int locator_filter_errid (THREAD_ENTRY * thread_p, int num_ignore_error_count, int *ignore_error_list);
static int locator_area_op_to_pruning_type (LC_COPYAREA_OPERATION op);

static void locator_incr_num_transient_classnames (int tran_index);
static void locator_decr_num_transient_classnames (int tran_index);
static int locator_get_num_transient_classnames (int tran_index);
static bool locator_is_exist_class_name_entry (THREAD_ENTRY * thread_p, LOCATOR_CLASSNAME_ENTRY * entry);

static DISK_ISVALID locator_repair_btree_by_delete (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid,
						    OID * inst_oid);

static void locator_generate_class_pseudo_oid (THREAD_ENTRY * thread_p, OID * class_oid);

static int redistribute_partition_data (THREAD_ENTRY * thread_p, OID * class_oid, int no_oids, OID * oid_list);
static bool locator_has_isolation_conflict (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context,
					    MVCC_REC_HEADER * recdes_header, SCAN_CODE * conflict_scan);
static int locator_last_version_is_ours (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, bool * ours);
static SCAN_CODE locator_lock_and_get_object_internal (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context,
						       LOCK lock_mode, bool transient, bool owner_bypass_ok,
						       bool * lock_acquired_p, MVCC_REC_HEADER * mvcc_header_p);
static SCAN_CODE locator_get_last_version_locked_at_select (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid,
							    RECDES * recdes, HEAP_SCANCACHE * scan_cache,
							    HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);
static DB_LOGICAL locator_mvcc_reev_cond_assigns (THREAD_ENTRY * thread_p, OID * class_oid, const OID * oid,
						  HEAP_SCANCACHE * scan_cache, RECDES * recdes,
						  MVCC_UPDDEL_REEV_DATA * mvcc_reev_data);
static DB_LOGICAL locator_mvcc_reeval_scan_filters (THREAD_ENTRY * thread_p, const OID * oid,
						    HEAP_SCANCACHE * scan_cache, RECDES * recdes,
						    UPDDEL_MVCC_COND_REEVAL * mvcc_cond_reeval, bool is_upddel);
static DB_LOGICAL locator_mvcc_reevaluate_filters (THREAD_ENTRY * thread_p, MVCC_SCAN_REEV_DATA * mvcc_reev_data,
						   const OID * oid, RECDES * recdes);
static DB_LOGICAL locator_mvcc_reev_cond_and_assignment (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache,
							 MVCC_REEV_DATA * mvcc_reev_data_p,
							 MVCC_REC_HEADER * mvcc_header_p,
							 const OID * curr_row_version_oid_p, RECDES * recdes);

/* lob */
static int locator_lob_make_dir_path (char *buf, const HFID * hfid, int attrid);

static int locator_fixup_oos_oids_in_recdes (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes,
					     bool require_all_oos_attrs, RECDES * old_recdes);
static int locator_oos_repl_find_lob_chain (LOG_TDES * tdes, int attrid);
static int locator_copy_reused_oos_stub (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * old_recdes,
					 const OR_ATTRIBUTE * attrepr, char *stub);
static int locator_repl_publish_reused_oos (THREAD_ENTRY * thread_p, int attrid);
/* *INDENT-OFF* */
static int locator_repl_discard_lob_chains (THREAD_ENTRY * thread_p, const HFID * hfid,
					    const cubmem::vector<OOS_REPL_LOB_CHAIN> & chains);
static LOG_RCVINDEX locator_oos_repl_rcvindex (const cubthread::entry::oos_published_ref & ref, bool is_internal_lob);
/* *INDENT-ON* */

/*
 * locator_initialize () - Initialize the locator on the server
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 * Note: Initialize the server transaction object locator.
 *       Currently, only the classname memory hash table is initialized.
 */
int
locator_initialize (THREAD_ENTRY * thread_p)
{
  RECDES peek = RECDES_INITIALIZER;	/* Record descriptor for peeking object */
  HFID root_hfid;
  OID class_oid;
  char *classname = NULL;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  LOCATOR_CLASSNAME_ENTRY *entry;

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return DISK_ERROR;
    }

  if (csect_enter (thread_p, CSECT_CT_OID_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
      return DISK_ERROR;
    }

  if (locator_Mht_classnames != NULL)
    {
      (void) mht_map (locator_Mht_classnames, locator_force_drop_class_name_entry, NULL);
    }
  else
    {
      locator_Mht_classnames =
	mht_create_on_heap (shmem_heap_id_unlimited (SHMEM_ID_HEAP_CACHE), "Memory hash Classname to OID",
			    CLASSNAME_CACHE_SIZE, mht_1strhash, mht_compare_strings_are_equal);
    }

  if (locator_Mht_classnames == NULL)
    {
      assert (false);
      goto error;
    }

  /* Find every single class */

  if (boot_find_root_heap (&root_hfid) != NO_ERROR || HFID_IS_NULL (&root_hfid))
    {
      goto error;
    }

  if (heap_scancache_start (thread_p, &scan_cache, &root_hfid, NULL, true, NULL) != NO_ERROR)
    {
      goto error;
    }

  OID_SET_NULL (&class_oid);

  while ((scan = heap_next (thread_p, &root_hfid, NULL, &class_oid, &peek, &scan_cache, PEEK,
			    HEAP_RECDES_DONT_CONSUME_RAW_BYTES)) == S_SUCCESS)
    {
      assert (!OID_ISNULL (&class_oid));

      classname = or_class_name (&peek);
      assert (classname != NULL);
      assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

      entry = ((LOCATOR_CLASSNAME_ENTRY *) shmem_alloc_unlimited (SHMEM_ID_HEAP_CACHE, sizeof (*entry)));
      if (entry == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*entry));
	  goto error;
	}

      entry->e_name = shmem_strdup_unlimited (SHMEM_ID_HEAP_CACHE, (char *) classname);
      if (entry->e_name == NULL)
	{
	  shmem_free_and_init (entry);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (classname) + 1));
	  goto error;
	}

      entry->e_tran_index = NULL_TRAN_INDEX;

      entry->e_current.action = LC_CLASSNAME_EXIST;
      COPY_OID (&entry->e_current.oid, &class_oid);
      LSA_SET_NULL (&entry->e_current.savep_lsa);
      entry->e_current.prev = NULL;

      assert (locator_is_exist_class_name_entry (thread_p, entry));

      if (mht_put (locator_Mht_classnames, entry->e_name, entry) == NULL)
	{
	  shmem_free_and_init (entry->e_name);
	  shmem_free_and_init (entry);
	  goto error;
	}
    }

  /* End the scan cursor */
  if (heap_scancache_end (thread_p, &scan_cache) != NO_ERROR || scan == S_ERROR)
    {
      goto error;
    }

  csect_exit (thread_p, CSECT_CT_OID_TABLE);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return NO_ERROR;

error:

  csect_exit (thread_p, CSECT_CT_OID_TABLE);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return DISK_ERROR;
}

/*
 * locator_finalize () - Terminates the locator on the server
 *
 * return: nothing
 *
 * Note:Terminate the object locator on the server. Currently, only
 *              the classname memory hash table is removed.
 */
void
locator_finalize (THREAD_ENTRY * thread_p)
{
  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We will leak resources. */
      assert (false);
      return;
    }

  if (locator_Mht_classnames == NULL)
    {
      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
      return;
    }

  if (csect_enter (thread_p, CSECT_CT_OID_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
      return;
    }

  (void) mht_map (locator_Mht_classnames, locator_force_drop_class_name_entry, NULL);

  mht_destroy (locator_Mht_classnames);
  locator_Mht_classnames = NULL;

  csect_exit (thread_p, CSECT_CT_OID_TABLE);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
}

/*
 * xlocator_reserve_class_names () - Reserve several classnames
 *
 * return: LC_FIND_CLASSNAME
 *                       (either of LC_CLASSNAME_RESERVED,
 *                                  LC_CLASSNAME_EXIST,
 *                                  LC_CLASSNAME_ERROR)
 *
 *   num_classes(in): Number of classes
 *   classnames(in): Names of the classes
 *   class_oids(in/out): Object identifiers of the classes
 */
LC_FIND_CLASSNAME
xlocator_reserve_class_names (THREAD_ENTRY * thread_p, const int num_classes, const char **classnames, OID * class_oids)
{
  int i = 0;
  LC_FIND_CLASSNAME result = LC_CLASSNAME_RESERVED;

  for (i = 0; i < num_classes; ++i)
    {
      assert (classnames[i] != NULL);
      assert (strlen (classnames[i]) < DB_MAX_IDENTIFIER_LENGTH);

      result = xlocator_reserve_class_name (thread_p, classnames[i], &class_oids[i]);
      if (result != LC_CLASSNAME_RESERVED)
	{
	  /* We could potentially revert the reservation but the transient entries should be properly cleaned up by the
	   * rollback so we don't really need to do this here. */
	  break;
	}
    }

  return result;
}

/*
 * xlocator_reserve_class_name () - Reserve a classname
 *
 * return: LC_FIND_CLASSNAME
 *                       (either of LC_CLASSNAME_RESERVED,
 *                                  LC_CLASSNAME_EXIST,
 *                                  LC_CLASSNAME_ERROR)
 *
 *   classname(in): Name of class
 *   class_oid(in/out): Object identifier of the class
 *
 * Note: Reserve the name of a class.
 *              If there is an entry on the memory classname table,
 *              we can proceed if the entry belongs to the current
 *              transaction, otherwise, we must wait until the transaction
 *              holding the entry terminates since the fate of the classname
 *              entry cannot be predicted. If the entry belongs to
 *              the current transaction, we can reserve the name only if the
 *              entry indicates that a class with such a name has been
 *              deleted or reserved. If there is not a entry with such a name,
 *              the classname is reserved or an error is returned.
 */
static LC_FIND_CLASSNAME
xlocator_reserve_class_name (THREAD_ENTRY * thread_p, const char *classname, OID * class_oid)
{
  LOCATOR_CLASSNAME_ENTRY *entry;
  LOCATOR_CLASSNAME_ACTION *old_action;
  LC_FIND_CLASSNAME reserve = LC_CLASSNAME_RESERVED;
  OID tmp_classoid;
  int tran_index;

  if (classname == NULL)
    {
      return LC_CLASSNAME_ERROR;
    }

  assert (classname != NULL);
  assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

start:
  reserve = LC_CLASSNAME_RESERVED;

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return LC_CLASSNAME_ERROR;
    }

  /* Is there any entries on the classname hash table ? */
  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);

  if (locator_is_exist_class_name_entry (thread_p, entry))
    {
      /* There is a class with such a name on the classname cache. */
      reserve = LC_CLASSNAME_EXIST;
    }
  else if (entry != NULL)
    {
      assert (entry->e_current.action != LC_CLASSNAME_EXIST);

      /*
       * We can only proceed if the entry belongs to the current transaction,
       * otherwise, we must lock the class associated with the classname and
       * retry the operation once the lock is granted.
       */
      if (entry->e_tran_index == tran_index)
	{
	  /*
	   * The name can be reserved only if it has been deleted or
	   * previously reserved. We allow double reservations in order for
	   * multiple table renaming to properly reserve all the names
	   * involved.
	   */
	  if (entry->e_current.action == LC_CLASSNAME_DELETED || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME
	      || (entry->e_current.action == LC_CLASSNAME_RESERVED && LSA_ISNULL (&entry->e_current.savep_lsa)))
	    {
	      /*
	       * The entry can be changed.
	       * Do we need to save the old action...just in case we do a
	       * partial rollback ?
	       */
	      if (!LSA_ISNULL (&entry->e_current.savep_lsa))
		{
		  /*
		   * There is a possibility of returning to this top LSA
		   * (savepoint). Save the action.. just in case
		   */
		  old_action =
		    (LOCATOR_CLASSNAME_ACTION *) shmem_alloc_unlimited (SHMEM_ID_HEAP_CACHE, sizeof (*old_action));

		  if (old_action == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*old_action));
		      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
		      return LC_CLASSNAME_ERROR;
		    }

		  *old_action = entry->e_current;
		  LSA_SET_NULL (&entry->e_current.savep_lsa);
		  entry->e_current.prev = old_action;
		}

	      entry->e_current.action = LC_CLASSNAME_RESERVED;
	      if (OID_ISNULL (class_oid))
		{
		  locator_generate_class_pseudo_oid (thread_p, class_oid);
		}
	      COPY_OID (&entry->e_current.oid, class_oid);

	      /* Add dummy log to make sure we can revert transient state change. See comment in
	       * xlocator_rename_class_name. Since reserve has been moved before any change (or flush) is done, same
	       * scenario can happen here. */
	      log_append_redo_data2 (thread_p, RVLOC_CLASSNAME_DUMMY, NULL, NULL, 0, 0, NULL);
	    }
	  else
	    {
	      assert ((entry->e_current.action == LC_CLASSNAME_RESERVED && !LSA_ISNULL (&entry->e_current.savep_lsa))
		      || entry->e_current.action == LC_CLASSNAME_RESERVED_RENAME);

	      reserve = LC_CLASSNAME_EXIST;
	    }
	}
      else
	{
	  COPY_OID (&tmp_classoid, &entry->e_current.oid);

	  /*
	   * The fate of this entry is known when the transaction holding
	   * this entry either commits or aborts. Get the lock and try again.
	   */

	  /*
	   * Exit from critical section since we are going to be suspended and
	   * then retry again.
	   */
	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

	  if (lock_object (thread_p, &tmp_classoid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      /*
	       * Unable to acquired lock
	       */
	      return LC_CLASSNAME_ERROR;
	    }
	  else
	    {
	      /*
	       * Try again
	       * Remove the lock.. since the above was a dirty read
	       */
	      lock_unlock_object (thread_p, &tmp_classoid, oid_Root_class_oid, SCH_M_LOCK, true);
	      goto start;
	    }
	}
    }
  else
    {
      entry = (LOCATOR_CLASSNAME_ENTRY *) shmem_alloc_unlimited (SHMEM_ID_HEAP_CACHE, sizeof (*entry));
      if (entry == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*entry));
	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
	  return LC_CLASSNAME_ERROR;
	}

      entry->e_name = shmem_strdup_unlimited (SHMEM_ID_HEAP_CACHE, (char *) classname);
      if (entry->e_name == NULL)
	{
	  shmem_free_and_init (entry);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (classname) + 1));
	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
	  return LC_CLASSNAME_ERROR;
	}

      entry->e_tran_index = tran_index;

      entry->e_current.action = LC_CLASSNAME_RESERVED;
      if (OID_ISNULL (class_oid))
	{
	  locator_generate_class_pseudo_oid (thread_p, class_oid);
	}
      COPY_OID (&entry->e_current.oid, class_oid);
      LSA_SET_NULL (&entry->e_current.savep_lsa);
      entry->e_current.prev = NULL;

      /* Add dummy log to make sure we can revert transient state change. See comment in xlocator_rename_class_name.
       * Since reserve has been moved before any change (or flush) is done, same scenario can happen here. */
      log_append_redo_data2 (thread_p, RVLOC_CLASSNAME_DUMMY, NULL, NULL, 0, 0, NULL);

      assert (locator_is_exist_class_name_entry (thread_p, entry) == false);

      if (mht_put (locator_Mht_classnames, entry->e_name, entry) == NULL)
	{
	  shmem_free_and_init (entry->e_name);
	  shmem_free_and_init (entry);
	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
	  return LC_CLASSNAME_ERROR;
	}

      locator_incr_num_transient_classnames (entry->e_tran_index);
    }

  /*
   * Note that the index has not been made permanently into the database.
   *      That is, it has not been inserted onto extendible hash.
   */

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  /*
   * Get the lock on the class if we were able to reserve the name
   */
  if (reserve == LC_CLASSNAME_RESERVED && entry != NULL)
    {
      assert (entry->e_tran_index == tran_index);

      if (lock_object (thread_p, class_oid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  /*
	   * Something wrong. Remove the entry from hash table.
	   */
	  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
	    {
	      assert (false);
	      return LC_CLASSNAME_ERROR;
	    }

	  if (entry->e_current.prev == NULL)
	    {
	      locator_decr_num_transient_classnames (entry->e_tran_index);

	      (void) mht_rem (locator_Mht_classnames, entry->e_name, NULL, NULL);

	      shmem_free_and_init (entry->e_name);
	      shmem_free_and_init (entry);
	    }
	  else
	    {
	      old_action = entry->e_current.prev;
	      entry->e_current = *old_action;
	      shmem_free_and_init (old_action);
	    }

	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

	  reserve = LC_CLASSNAME_ERROR;
	}
    }

  return reserve;
}

/*
 * xlocator_get_reserved_class_name_oid () - Is class name reserved by this
 *					transaction?
 *
 * return          : Error code.
 * thread_p (in)   : Thread entry.
 * classname (in)  : Class name.
 * class_oid (out) : Class OID.
 */
int
xlocator_get_reserved_class_name_oid (THREAD_ENTRY * thread_p, const char *classname, OID * class_oid)
{
  int tran_index;
  LOCATOR_CLASSNAME_ENTRY *entry;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  if (csect_enter_as_reader (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      return ER_FAILED;
    }
  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
  if (entry == NULL)
    {
      assert (false);
      goto error;
    }

  if (entry->e_current.action != LC_CLASSNAME_RESERVED)
    {
      assert (false);
      goto error;
    }

  if (entry->e_tran_index != tran_index)
    {
      assert (false);
      goto error;
    }

  COPY_OID (class_oid, &entry->e_current.oid);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return NO_ERROR;

error:
  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
  return ER_FAILED;
}

/*
 * xlocator_delete_class_name () - Remove a classname
 *
 * return: LC_FIND_CLASSNAME (either of LC_CLASSNAME_DELETED,
 *                                      LC_CLASSNAME_ERROR)
 *
 *   classname(in): Name of the class to delete
 *
 * Note: Indicate that a classname has been deleted.
 *              A classname to OID entry is created in memory to indicate the
 *              deletion.
 *              If there is an entry on the memory classname table,
 *              we can proceed if the entry belongs to the current
 *              transaction, otherwise, we must wait until the transaction
 *              holding the entry terminates since the fate of the classname
 *              entry cannot be predicted. If the entry belongs to
 *              the current transaction, we can delete the name only if the
 *              entry indicates that a class with such a name has been
 *              reserved. If there is not a entry with such a namek,
 *              the deleted class is locked and a entry is created informing
 *              of the deletion.
 */
LC_FIND_CLASSNAME
xlocator_delete_class_name (THREAD_ENTRY * thread_p, const char *classname)
{
  LOCATOR_CLASSNAME_ENTRY *entry;
  LOCATOR_CLASSNAME_ACTION *old_action;
  LC_FIND_CLASSNAME classname_delete = LC_CLASSNAME_DELETED;
  OID tmp_classoid;
  int tran_index;

  if (classname == NULL)
    {
      return LC_CLASSNAME_ERROR;
    }

  assert (classname != NULL);
  assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

start:
  classname_delete = LC_CLASSNAME_DELETED;

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return LC_CLASSNAME_ERROR;
    }

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
  if (entry != NULL)
    {
      assert (entry->e_tran_index == NULL_TRAN_INDEX || entry->e_tran_index == tran_index);

      COPY_OID (&tmp_classoid, &entry->e_current.oid);
    }

  if (locator_is_exist_class_name_entry (thread_p, entry))
    {
      /* There is a class with such a name on the classname cache. We should convert it to transient one. */
      entry->e_tran_index = tran_index;
      entry->e_current.action = LC_CLASSNAME_DELETED;

      locator_incr_num_transient_classnames (entry->e_tran_index);
    }
  else if (entry != NULL)
    {
      assert (entry->e_current.action != LC_CLASSNAME_EXIST);
      assert (entry->e_tran_index == tran_index);

      /*
       * We can only proceed if the entry belongs to the current transaction,
       * otherwise, we must lock the class associated with the classname and
       * retry the operation once the lock is granted.
       */
      if (entry->e_tran_index == tran_index)
	{
	  /*
	   * The name can be deleted only if it has been reserved by current
	   * transaction
	   */
	  if (entry->e_current.action == LC_CLASSNAME_DELETED || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME)
	    {
	      classname_delete = LC_CLASSNAME_ERROR;
	      goto error;
	    }

	  assert (entry->e_current.action == LC_CLASSNAME_RESERVED
		  || entry->e_current.action == LC_CLASSNAME_RESERVED_RENAME);

	  /*
	   * The entry can be changed.
	   * Do we need to save the old action...just in case we do a partial
	   * rollback ?
	   */
	  if (!LSA_ISNULL (&entry->e_current.savep_lsa))
	    {
	      /*
	       * There is a possibility of returning to this top LSA (savepoint).
	       * Save the action.. just in case
	       */
	      old_action =
		(LOCATOR_CLASSNAME_ACTION *) shmem_alloc_unlimited (SHMEM_ID_HEAP_CACHE, sizeof (*old_action));
	      if (old_action == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*old_action));
		  classname_delete = LC_CLASSNAME_ERROR;
		  goto error;
		}

	      *old_action = entry->e_current;
	      LSA_SET_NULL (&entry->e_current.savep_lsa);
	      entry->e_current.prev = old_action;
	    }

	  entry->e_current.action = LC_CLASSNAME_DELETED;
	}
      else
	{
	  /*
	   * Do not know the fate of this entry until the transaction holding
	   * this entry either commits or aborts. Get the lock and try again.
	   */

	  /*
	   * Exit from critical section since we are going to be suspended and
	   * then retry again.
	   */

	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

	  if (lock_object (thread_p, &tmp_classoid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      /*
	       * Unable to acquired lock
	       */
	      return LC_CLASSNAME_ERROR;
	    }
	  else
	    {
	      /*
	       * Try again
	       * Remove the lock.. since the above was a dirty read
	       */
	      lock_unlock_object (thread_p, &tmp_classoid, oid_Root_class_oid, SCH_M_LOCK, true);
	      goto start;
	    }
	}
    }
  else
    {
      /* Some kind of failure. We must notify the error to the caller. */
      classname_delete = LC_CLASSNAME_ERROR;
    }

error:
  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  /*
   * We do not need to lock the entry->oid since it has already been locked
   * in exclusive mode when the class was deleted or renamed. Avoid duplicate
   * calls.
   */

  /* Note that the index has not been dropped permanently from the database */
  return classname_delete;
}

/*
 * xlocator_rename_class_name () - Rename a classname
 *
 * return: LC_FIND_CLASSNAME
 *                       (either of LC_CLASSNAME_RESERVED_RENAME,
 *                                  LC_CLASSNAME_EXIST,
 *                                  LC_CLASSNAME_ERROR)
 *
 *   oldname(in): Old name of class
 *   newname(in): New name of class
 *   class_oid(in/out): Object identifier of the class
 *
 * Note: Rename a class in transient form.
 */
LC_FIND_CLASSNAME
xlocator_rename_class_name (THREAD_ENTRY * thread_p, const char *oldname, const char *newname, OID * class_oid)
{
  LOCATOR_CLASSNAME_ENTRY *entry;
  LC_FIND_CLASSNAME renamed;
  int tran_index;

  if (oldname == NULL || newname == NULL)
    {
      return LC_CLASSNAME_ERROR;
    }

  assert (oldname != NULL);
  assert (strlen (oldname) < 255);
  assert (newname != NULL);
  assert (strlen (newname) < 255);
  assert (!OID_ISNULL (class_oid));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  renamed = xlocator_reserve_class_name (thread_p, newname, class_oid);
  if (renamed != LC_CLASSNAME_RESERVED)
    {
      return renamed;
    }

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return LC_CLASSNAME_ERROR;
    }

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, newname);
  if (entry != NULL)
    {
      assert (entry->e_current.action == LC_CLASSNAME_RESERVED);

      entry->e_current.action = LC_CLASSNAME_RESERVED_RENAME;
      renamed = xlocator_delete_class_name (thread_p, oldname);
      entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, oldname);
      if (renamed == LC_CLASSNAME_DELETED && entry != NULL)
	{
	  entry->e_current.action = LC_CLASSNAME_DELETED_RENAME;
	  renamed = LC_CLASSNAME_RESERVED_RENAME;

	  /* Add new name to modified list, to correctly restore in case of abort. */
	  if (log_add_to_modified_class_list (thread_p, newname, class_oid) != NO_ERROR)
	    {
	      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
	      return LC_CLASSNAME_ERROR;
	    }

	  /* We need to add a dummy log here. If rename is the first clause of alter statement, there will be no log
	   * entries between parent system savepoint and next flush. Next flush will start a system operation which
	   * will mark the delete action of old class name with same LSA as parent system savepoint. Therefore, the
	   * delete action is not removed when alter statement is aborted and a new table with the same name may be
	   * created. */
	  log_append_redo_data2 (thread_p, RVLOC_CLASSNAME_DUMMY, NULL, NULL, 0, 0, NULL);
	}
      else
	{
	  entry = ((LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, newname));
	  if (entry == NULL)
	    {
	      renamed = LC_CLASSNAME_ERROR;
	      goto error;
	    }

	  assert (locator_is_exist_class_name_entry (thread_p, entry) == false);
	  assert (entry->e_tran_index == tran_index);

	  if (csect_enter (thread_p, CSECT_CT_OID_TABLE, INF_WAIT) != NO_ERROR)
	    {
	      assert (false);
	      renamed = LC_CLASSNAME_ERROR;
	      goto error;
	    }

	  if (locator_drop_class_name_entry (thread_p, newname, NULL) != NO_ERROR)
	    {
	      csect_exit (thread_p, CSECT_CT_OID_TABLE);
	      renamed = LC_CLASSNAME_ERROR;
	      goto error;
	    }

	  csect_exit (thread_p, CSECT_CT_OID_TABLE);
	}
    }

error:

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return renamed;
}

/*
 * xlocator_find_class_oid () - Find oid of a classname
 *
 * return: LC_FIND_CLASSNAME
 *                       (either of LC_CLASSNAME_EXIST,
 *                                  LC_CLASSNAME_DELETED,
 *                                  LC_CLASSNAME_ERROR)
 *
 *   classname(in): Name of class to find
 *   class_oid(out): Set as a side effect
 *   lock(in): Lock to acquire for the class
 *
 * Note: Find the class identifier of the given class name and lock the
 *              class with the given mode.
 *              If there is an entry on the memory classname table,
 *              we can proceed if the entry belongs to the current
 *              transaction, otherwise, we must wait until the transaction
 *              holding the entry terminates since the fate of the classname
 *              entry cannot be predicted.
 */
LC_FIND_CLASSNAME
xlocator_find_class_oid (THREAD_ENTRY * thread_p, const char *classname, OID * class_oid, LOCK lock)
{
  int tran_index;
  LOCATOR_CLASSNAME_ENTRY *entry;
  LOCK tmp_lock;
  LC_FIND_CLASSNAME find = LC_CLASSNAME_EXIST;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

start:
  find = LC_CLASSNAME_EXIST;

  if (csect_enter_as_reader (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      return LC_CLASSNAME_ERROR;
    }

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);

  if (entry != NULL)
    {
      COPY_OID (class_oid, &entry->e_current.oid);
      assert (find == LC_CLASSNAME_EXIST);
    }

  if (locator_is_exist_class_name_entry (thread_p, entry))
    {
      assert (find == LC_CLASSNAME_EXIST);	/* OK, go ahead */
    }
  else if (entry != NULL)
    {
      assert (entry->e_current.action != LC_CLASSNAME_EXIST);

      /*
       * We can only proceed if the entry belongs to the current transaction,
       * otherwise, we must lock the class associated with the classname and
       * retry the operation once the lock is granted.
       */
      assert (find == LC_CLASSNAME_EXIST);

      if (entry->e_tran_index == tran_index)
	{
	  if (entry->e_current.action == LC_CLASSNAME_DELETED || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME)
	    {
	      OID_SET_NULL (class_oid);	/* clear */
	      find = LC_CLASSNAME_DELETED;
	    }
	  else
	    {
	      assert (find == LC_CLASSNAME_EXIST);	/* OK, go ahead */
	    }
	}
      else
	{
	  /*
	   * Do not know the fate of this entry until the transaction is
	   * committed or aborted. Get the lock and try again.
	   */
	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

	  if (lock != NULL_LOCK)
	    {
	      tmp_lock = lock;
	    }
	  else
	    {
	      tmp_lock = IS_LOCK;
	    }

	  if (lock_object (thread_p, class_oid, oid_Root_class_oid, tmp_lock, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      /*
	       * Unable to acquired lock
	       */
	      OID_SET_NULL (class_oid);	/* clear */
	      return LC_CLASSNAME_ERROR;
	    }
	  else
	    {
	      /*
	       * Try again
	       * Remove the lock.. since the above was a dirty read
	       */
	      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, tmp_lock, true);
	      goto start;
	    }
	}
    }
  else
    {
      find = LC_CLASSNAME_DELETED;
    }

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  if (lock != NULL_LOCK && find == LC_CLASSNAME_EXIST)
    {
      /* Now acquired the desired lock */
      if (lock_object (thread_p, class_oid, oid_Root_class_oid, lock, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  /*
	   * Unable to acquired lock
	   */
	  OID_SET_NULL (class_oid);	/* clear */
	  find = LC_CLASSNAME_ERROR;
	}
      else
	{
	  lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, lock, false);
	}
    }

#if !defined(NDEBUG)
  if (find == LC_CLASSNAME_EXIST)
    {
      assert (!OID_ISNULL (class_oid));
    }
  else if (find == LC_CLASSNAME_ERROR)
    {
      assert (OID_ISNULL (class_oid));
    }
#endif

  return find;
}

/*
 * locator_permoid_class_name () - Change reserve name with permanent oid
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   classname(in): Name of class
 *   class_oid(in):  New OID
 *
 * Note: Update the entry for the given classname with the
 *              given class identifier. The entry must belong to the
 *              current transaction.
 */
static int
locator_permoid_class_name (THREAD_ENTRY * thread_p, const char *classname, const OID * class_oid)
{
  LOCATOR_CLASSNAME_ENTRY *entry;
  LOCATOR_CLASSNAME_ACTION *old_action;
  int error_code = NO_ERROR;

  /* Is there any entries on the classname hash table ? */
  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      return ER_FAILED;
    }

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
  if (entry == NULL || entry->e_tran_index != LOG_FIND_THREAD_TRAN_INDEX (thread_p))
    {
      assert (false);
      error_code = ER_FAILED;
      goto error;		/* should be impossible */
    }

  assert (locator_is_exist_class_name_entry (thread_p, entry) == false);
  assert (entry->e_tran_index == LOG_FIND_THREAD_TRAN_INDEX (thread_p));

  if (entry->e_current.action != LC_CLASSNAME_EXIST)
    {
      /*
       * Remove the old lock entry. The new entry has already been acquired by
       * the caller
       */
      lock_unlock_object (thread_p, &entry->e_current.oid, oid_Root_class_oid, X_LOCK, true);

      /*
       * Do we need to save the old action...just in case we do a partial
       * rollback ?
       */
      if (!LSA_ISNULL (&entry->e_current.savep_lsa))
	{
	  /*
	   * There is a possibility of returning to this top LSA (savepoint).
	   * Save the action.. just in case
	   */
	  old_action = (LOCATOR_CLASSNAME_ACTION *) shmem_alloc_unlimited (SHMEM_ID_HEAP_CACHE, sizeof (*old_action));
	  if (old_action == NULL)
	    {
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, sizeof (*old_action));
	      goto error;
	    }

	  *old_action = entry->e_current;
	  LSA_SET_NULL (&entry->e_current.savep_lsa);
	  entry->e_current.prev = old_action;
	}

      COPY_OID (&entry->e_current.oid, class_oid);
    }

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  assert (error_code == NO_ERROR);

  return NO_ERROR;

error:

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  assert (error_code != NO_ERROR);

  return error_code;
}

/*
 * locator_drop_transient_class_name_entries () - Drop transient classname entries
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   savep_lsa(in): up to given LSA
 *
 * Note: Remove all the classname transient entries of the given
 *              transaction up to the given savepoint.
 *              This is done when the transaction terminates.
 */
int
locator_drop_transient_class_name_entries (THREAD_ENTRY * thread_p, LOG_LSA * savep_lsa)
{
  int tran_index;
  LOG_TDES *tdes;		/* Transaction descriptor */
  int error_code = NO_ERROR;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  if (tran_index != NULL_TRAN_INDEX)
    {
      if (locator_get_num_transient_classnames (tran_index) <= 0)
	{
	  return NO_ERROR;
	}
    }

  tdes = LOG_FIND_TDES (tran_index);

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return ER_FAILED;
    }

  if (csect_enter (thread_p, CSECT_CT_OID_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
      return ER_FAILED;
    }

  // *INDENT-OFF*
  const auto lambda_func = [&error_code, &thread_p, &savep_lsa] (const tx_transient_class_entry & t, bool & stop)
    {
      error_code = locator_drop_class_name_entry (thread_p, t.get_classname (), savep_lsa);
      if (error_code != NO_ERROR)
	{
	  assert (false);
	  stop = true;
	}
    };
  // *INDENT-ON*
  tdes->m_modified_classes.map (lambda_func);
  assert (locator_get_num_transient_classnames (tran_index) >= 0);

  /* defence for commit or rollback; include partial rollback */
  if (tran_index != NULL_TRAN_INDEX)
    {
      if (locator_get_num_transient_classnames (tran_index) > 0)
	{
	  (void) mht_map (locator_Mht_classnames, locator_defence_drop_class_name_entry, savep_lsa);
	}
    }

  if (error_code == NO_ERROR)
    {
      /* defence for commit or rollback; exclude partial rollback */
      if (savep_lsa == NULL)
	{
	  if (locator_get_num_transient_classnames (tran_index) != 0)
	    {
	      assert (false);	/* something wrong */
	      error_code = ER_FAILED;
	    }
	}
    }

  csect_exit (thread_p, CSECT_CT_OID_TABLE);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return error_code;
}

/*
 * locator_drop_class_name_entry () - Remove one transient entry
 *
 * return: NO_ERROR or error code
 *
 *   thread_p(in):
 *   classname(in): The classname (key)
 *   savep_lsa(in): up to given LSA
 *
 * Note: Remove transient entry if it belongs to current transaction.
 */
static int
locator_drop_class_name_entry (THREAD_ENTRY * thread_p, const char *classname, LOG_LSA * savep_lsa)
{
  int tran_index;
  LOG_TDES *tdes;		/* Transaction descriptor */
  LOCATOR_CLASSNAME_ENTRY *entry;
  LOCATOR_CLASSNAME_ACTION *old_action;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tdes = LOG_FIND_TDES (tran_index);

  assert (csect_check_own (thread_p, CSECT_CT_OID_TABLE) == 1);
  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
  if (entry == NULL)
    {
      /* table is dropped by myself; not exist */
      return NO_ERROR;		/* do nothing */
    }

  if (!(entry->e_tran_index == NULL_TRAN_INDEX || entry->e_tran_index == tran_index))
    {
      /* table is dropped by myself and reserved by other tranx */
      return NO_ERROR;
    }

  assert (entry->e_name != NULL);
  assert (!OID_ISNULL (&entry->e_current.oid));

#if !defined(NDEBUG)
  if (entry->e_current.action == LC_CLASSNAME_EXIST)
    {
      assert (locator_is_exist_class_name_entry (thread_p, entry));
    }
#endif

  assert (savep_lsa == NULL || !LSA_ISNULL (savep_lsa));

  if (locator_is_exist_class_name_entry (thread_p, entry) == false)
    {
      assert (entry->e_tran_index == tran_index);

      if (savep_lsa == NULL && tdes->state != TRAN_UNACTIVE_ABORTED)
	{
	  /* is commit; get current */
	  while (entry->e_current.prev != NULL)
	    {
	      old_action = entry->e_current.prev;
	      entry->e_current.prev = old_action->prev;
	      shmem_free_and_init (old_action);
	    }
	  assert (entry->e_current.prev == NULL);

	  locator_decr_num_transient_classnames (entry->e_tran_index);

	  if (entry->e_current.action == LC_CLASSNAME_RESERVED
	      || entry->e_current.action == LC_CLASSNAME_RESERVED_RENAME)
	    {
	      entry->e_tran_index = NULL_TRAN_INDEX;

	      entry->e_current.action = LC_CLASSNAME_EXIST;
	      LSA_SET_NULL (&entry->e_current.savep_lsa);

	      assert (locator_is_exist_class_name_entry (thread_p, entry));
	    }
	  else
	    {
	      assert (entry->e_current.action == LC_CLASSNAME_DELETED
		      || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME);

	      (void) locator_force_drop_class_name_entry (entry->e_name, entry, NULL);
	      entry = NULL;	/* clear */
	    }
	}
      else
	{
	  /* is rollback or partial rollback; get prev */
	  while (savep_lsa == NULL	/* is rollback */
		 || LSA_ISNULL (&entry->e_current.savep_lsa) || LSA_LT (savep_lsa, &entry->e_current.savep_lsa))
	    {
	      if (entry->e_current.prev == NULL)
		{
		  break;
		}

	      /* the previous action can have another OID, and a new class can take the OID of this one */
	      (void) catcls_remove_entry (thread_p, &entry->e_current.oid);

	      old_action = entry->e_current.prev;
	      entry->e_current = *old_action;
	      shmem_free_and_init (old_action);
	    }

	  if (savep_lsa == NULL	/* is rollback */
	      || LSA_ISNULL (&entry->e_current.savep_lsa) || LSA_LT (savep_lsa, &entry->e_current.savep_lsa))
	    {
	      assert (entry->e_current.prev == NULL);

	      locator_decr_num_transient_classnames (entry->e_tran_index);

	      if (entry->e_current.action == LC_CLASSNAME_DELETED
		  || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME)
		{
		  entry->e_tran_index = NULL_TRAN_INDEX;

		  entry->e_current.action = LC_CLASSNAME_EXIST;
		  LSA_SET_NULL (&entry->e_current.savep_lsa);

		  assert (locator_is_exist_class_name_entry (thread_p, entry));
		}
	      else
		{
		  assert (entry->e_current.action == LC_CLASSNAME_RESERVED
			  || entry->e_current.action == LC_CLASSNAME_RESERVED_RENAME);

		  (void) locator_force_drop_class_name_entry (entry->e_name, entry, NULL);
		  entry = NULL;	/* clear */
		}
	    }
	}			/* else */
    }

#if !defined(NDEBUG)
  /* check iff permanent entry */
  if (locator_is_exist_class_name_entry (thread_p, entry))
    {
      OID class_oid;

      COPY_OID (&class_oid, &entry->e_current.oid);

      if (class_oid.slotid <= 0 || class_oid.volid < 0 || class_oid.pageid < 0)
	{
	  assert (false);
	}

      if (disk_is_page_sector_reserved_with_debug_crash (thread_p, class_oid.volid, class_oid.pageid, true)
	  != DISK_VALID)
	{
	  assert (false);
	}
    }
#endif

  return NO_ERROR;
}

/*
 * locator_defence_drop_class_name_entry () - Remove one transient entry
 *
 * return: NO_ERROR or error code
 *
 *   name(in):
 *   ent(in):
 *   args(in):
 *
 * Note: Remove transient entry if it belongs to current transaction.
 */
static int
locator_defence_drop_class_name_entry (const void *name, void *ent, void *args)
{
  LOCATOR_CLASSNAME_ENTRY *entry = (LOCATOR_CLASSNAME_ENTRY *) ent;
  LOG_LSA *savep_lsa = (LOG_LSA *) args;
  THREAD_ENTRY *thread_p;
  int tran_index;

  thread_p = thread_get_thread_entry_info ();

  assert (csect_check_own (thread_p, CSECT_CT_OID_TABLE) == 1);
  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  assert (tran_index != NULL_TRAN_INDEX);

#if !defined(NDEBUG)
  if (locator_is_exist_class_name_entry (thread_p, entry))
    {
      OID class_oid;

      COPY_OID (&class_oid, &entry->e_current.oid);

      assert (heap_does_exist (thread_p, oid_Root_class_oid, &class_oid));

      /* check class_oid */
      if (class_oid.slotid <= 0 || class_oid.volid < 0 || class_oid.pageid < 0)
	{
	  assert (false);
	}

      if (disk_is_page_sector_reserved_with_debug_crash (thread_p, class_oid.volid, class_oid.pageid, true)
	  != DISK_VALID)
	{
	  assert (false);
	}
    }
#endif

  /* check iff uncleared entry */
  if (entry->e_tran_index == tran_index)
    {
      assert (entry->e_tran_index != NULL_TRAN_INDEX);

      (void) locator_drop_class_name_entry (thread_p, entry->e_name, savep_lsa);
    }

  return NO_ERROR;
}

/*
 * locator_force_drop_class_name_entry () -
 *
 * return:
 *
 *   name(in):
 *   ent(in):
 *   args(in): Not used
 */
static int
locator_force_drop_class_name_entry (const void *name, void *ent, void *args)
{
  THREAD_ENTRY *thread_p;
  LOCATOR_CLASSNAME_ENTRY *entry = (LOCATOR_CLASSNAME_ENTRY *) ent;
  LOCATOR_CLASSNAME_ACTION *old_action;
  OID class_oid;

  thread_p = thread_get_thread_entry_info ();

  assert (csect_check_own (thread_p, CSECT_CT_OID_TABLE) == 1);
  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  COPY_OID (&class_oid, &entry->e_current.oid);

  while (entry->e_current.prev != NULL)
    {
      old_action = entry->e_current.prev;
      entry->e_current = *old_action;
      shmem_free_and_init (old_action);
    }

  (void) mht_rem (locator_Mht_classnames, name, NULL, NULL);

  shmem_free_and_init (entry->e_name);
  shmem_free_and_init (entry);

  (void) catcls_remove_entry (thread_p, &class_oid);

  return NO_ERROR;
}

/*
 * locator_savepoint_transient_class_name_entries () - Reset savepoint of
 *                                                     classname entries
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   savep_lsa(in): LSA of a possible rollback point
 *
 * Note: Reset the classname entries of the current
 *              transaction with the given LSA address. This is done when a
 *              new savepoint is taken or top system operations is started
 */
int
locator_savepoint_transient_class_name_entries (THREAD_ENTRY * thread_p, LOG_LSA * savep_lsa)
{
  int tran_index;
  LOG_TDES *tdes;		/* Transaction descriptor */
  int error_code = NO_ERROR;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  if (tran_index != NULL_TRAN_INDEX)
    {
      if (locator_get_num_transient_classnames (tran_index) <= 0)
	{
	  return NO_ERROR;
	}
    }

  tdes = LOG_FIND_TDES (tran_index);

  if (tdes->m_modified_classes.empty ())
    {
      /* We may have new transient classnames or dropping classnames whose heap files have not yet been updated; Then,
       * Those classnames have not been added to the modifed list Refer locator_defence_drop_class_name_entry () */
      return NO_ERROR;		/* do nothing */
    }

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return ER_FAILED;
    }

  // *INDENT-OFF*
  const auto lambda_func = [&error_code, &savep_lsa] (const tx_transient_class_entry & t, bool & stop)
    {
      error_code = locator_savepoint_class_name_entry (t.get_classname (), savep_lsa);
      if (error_code != NO_ERROR)
	{
	  assert (false);
	  stop = true;
	}
    };
  // *INDENT-ON*
  tdes->m_modified_classes.map (lambda_func);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return error_code;
}

/*
 * locator_savepoint_class_name_entry () - Savepoint one transient entry
 *
 * return: NO_ERROR
 *
 *   classname(in):  The classname
 *   savep_lsa(in): LSA of a possible rollback point
 *
 * Note: Savepoint a transient entry if it belongs to current
 *              transaction and it does not have a savepoint as the last
 *              modified point.
 */
static int
locator_savepoint_class_name_entry (const char *classname, LOG_LSA * savep_lsa)
{
  THREAD_ENTRY *thread_p;
  int tran_index;
  LOCATOR_CLASSNAME_ENTRY *entry;

  thread_p = thread_get_thread_entry_info ();

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
  if (entry == NULL)
    {
      /* table is dropped by myself; not exist */
      return NO_ERROR;		/* do nothing */
    }

  if (!(entry->e_tran_index == NULL_TRAN_INDEX || entry->e_tran_index == tran_index))
    {
      /* table is dropped by myself and reserved by other tranx */
      return NO_ERROR;		/* do nothing */
    }

  assert (entry->e_name != NULL);
  assert (!OID_ISNULL (&entry->e_current.oid));

  /* check iff need to savepoint */
  if (locator_is_exist_class_name_entry (thread_p, entry) == false)
    {
      assert (entry->e_tran_index == tran_index);

      if (LSA_ISNULL (&entry->e_current.savep_lsa))
	{
	  LSA_COPY (&entry->e_current.savep_lsa, savep_lsa);
	}
    }

  return NO_ERROR;
}

/*
 * locator_print_class_name () - Print an entry of classname memory hash table
 *
 * return: always return true
 *
 *   outfp(in): FILE stream where to dump the entry
 *   key(in): Classname
 *   ent(in): The entry associated with classname
 *   args(in): class No
 *
 * Note:Print an entry of the classname memory hash table.
 */
static int
locator_print_class_name (THREAD_ENTRY * thread_p, FILE * outfp, const void *key, void *ent, void *args)
{
  LOCATOR_CLASSNAME_ENTRY *entry = (LOCATOR_CLASSNAME_ENTRY *) ent;
  int *class_no_p = (int *) args;
  LOCATOR_CLASSNAME_ACTION *action;
  const char *str_action;
  int i;
  int key_size;

  assert (class_no_p != NULL);

  fprintf (outfp, "   %2d   %s   ", *class_no_p, (char *) key);
  (*class_no_p)++;
  key_size = strlen ((char *) key);
  for (i = 0; i < (29 - key_size); i++)
    {
      fprintf (outfp, " ");
    }
  fprintf (outfp, "TRAN_INDEX = %d\n", entry->e_tran_index);

  action = &entry->e_current;
  while (action != NULL)
    {
      switch (action->action)
	{
	case LC_CLASSNAME_RESERVED:
	  str_action = "LC_CLASSNAME_RESERVE";
	  break;
	case LC_CLASSNAME_DELETED:
	  str_action = "LC_CLASSNAME_DELETED";
	  break;
	case LC_CLASSNAME_EXIST:
	  str_action = "LC_CLASSNAME_EXIST";
	  break;
	case LC_CLASSNAME_RESERVED_RENAME:
	  str_action = "LC_CLASSNAME_RESERVED_RENAME";
	  break;
	case LC_CLASSNAME_DELETED_RENAME:
	  str_action = "LC_CLASSNAME_DELETED_RENAME";
	  break;
	default:
	  assert (action->action == LC_CLASSNAME_ERROR);
	  str_action = "UNKNOWN";
	  break;
	}
      fprintf (outfp, "           action = %s, OID = %d|%d|%d, Save_Lsa = %lld|%d\n", str_action, action->oid.volid,
	       action->oid.pageid, action->oid.slotid, LSA_AS_ARGS (&action->savep_lsa));
      action = action->prev;
    }

  return (true);
}

/*
 * locator_dump_class_names () - Dump all classname entries
 *
 * return:
 *
 *    out_fp(in): output file
 *
 * Note:Dump all names of classes and their corresponding OIDs.
 *              This function is used for debugging purposes.
 */
void
locator_dump_class_names (THREAD_ENTRY * thread_p, FILE * out_fp)
{
  int class_no;

#if defined(NDEBUG)		/* skip at debug build */
  if (csect_enter_as_reader (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      assert (false);
      return;
    }
#endif

  class_no = 1;			/* init */
  (void) mht_dump (thread_p, out_fp, locator_Mht_classnames, false, locator_print_class_name, &class_no);

#if defined(NDEBUG)		/* skip at debug build */
  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
#endif
}

/*
 * locator_generate_class_pseudo_oid () - Generate a pseudo-OID to be used
 *					  by reserved class name until a
 *					  permanent one is provided.
 *
 * return :
 * thread_p (in) :
 * class_oid (in) :
 */
static void
locator_generate_class_pseudo_oid (THREAD_ENTRY * thread_p, OID * class_oid)
{
  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  class_oid->volid = -2;
  class_oid->slotid = -2;
  class_oid->pageid = locator_Pseudo_pageid_crt;

  if (locator_Pseudo_pageid_crt == locator_Pseudo_pageid_last)
    {
      locator_Pseudo_pageid_crt = locator_Pseudo_pageid_first;
    }
  else
    {
      locator_Pseudo_pageid_crt--;
    }
}

/*
 * locator_check_class_on_heap () - Check the classname on the heap object
 *
 * return: NO_ERROR continue checking, error code stop checking, bad error
 *
 *   name(in): The expected class name
 *   ent(in):
 *   args(out): Could be set as a side effect to either: DISK_INVALID,
 *              DISK_ERROR when an inconsistency is found. Otherwise, it is
 *              left in touch. The caller should initialize it to DISK_VALID
 *
 * Note: Check if the classname of the class associated with ent
 *       is the same as the given class name.
 *       If class does not exist, or its name is different from the
 *       given one, isvalid is set to DISK_INVALID. In the case of other
 *       kind of error, isvalid is set to DISK_ERROR.
 *       If isvalid is set to DISK_ERROR, we return false to stop
 *       the map hash, otherwise, we return true to continue.
 */
static int
locator_check_class_on_heap (const void *name, void *ent, void *args)
{
  THREAD_ENTRY *thread_p;
  LOCATOR_CLASSNAME_ENTRY *entry = (LOCATOR_CLASSNAME_ENTRY *) ent;
  DISK_ISVALID *isvalid = (DISK_ISVALID *) args;
  const char *classname;
  char *heap_classname;
  OID *class_oid;

  thread_p = thread_get_thread_entry_info ();

  assert (csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE) == 1);

  if (entry->e_current.action != LC_CLASSNAME_EXIST)
    {
      /* is not permanent classname */
      return NO_ERROR;
    }

  classname = (char *) name;
  class_oid = &entry->e_current.oid;

  if (heap_get_class_name_alloc_if_diff (thread_p, class_oid, (char *) classname, &heap_classname) != NO_ERROR
      || heap_classname == NULL)
    {
      if (er_errid () == ER_HEAP_UNKNOWN_OBJECT)
	{
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_CLASSNAME_TYPE4, 4, classname,
		  class_oid->volid, class_oid->pageid, class_oid->slotid);
	  *isvalid = DISK_INVALID;
	}
      else
	{
	  *isvalid = DISK_ERROR;
	}

      goto error;
    }

  /* Compare the classname pointers. If the same pointers classes are the same since the class was no malloc */
  if (heap_classname != classname)
    {
      /* Different names */
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_CLASSNAME_TYPE1, 5, class_oid->volid,
	      class_oid->pageid, class_oid->slotid, classname, heap_classname);
      *isvalid = DISK_INVALID;
      shmem_free_and_init (heap_classname);
    }

error:
  if (*isvalid == DISK_ERROR)
    {
      return ER_FAILED;
    }
  else
    {
      return NO_ERROR;
    }
}

/*
 * locator_check_class_names () - Check classname consistency
 *
 * return: DISK_ISVALID
 *
 * Note: Check the consistency of the classname_to_oid and the heap of
 *              classes and vice versa.
 */
DISK_ISVALID
locator_check_class_names (THREAD_ENTRY * thread_p)
{
  DISK_ISVALID isvalid;
  RECDES peek = RECDES_INITIALIZER;	/* Record descriptor for peeking object */
  HFID root_hfid;
  OID class_oid;
  char *classname = NULL;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  LOCATOR_CLASSNAME_ENTRY *entry;

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      return DISK_ERROR;
    }

  if (csect_enter (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
    {
      /* Some kind of failure. We must notify the error to the caller. */
      assert (false);
      return DISK_ERROR;
    }

  /*
   * CHECK 1: Each class that is found by scanning the heap of classes, must
   *          be part of the permanent classname_to_oid table.
   */

  /* Find the heap for the classes */

  /* Find every single class */

  if (boot_find_root_heap (&root_hfid) != NO_ERROR || HFID_IS_NULL (&root_hfid))
    {
      goto error;
    }

  if (heap_scancache_start (thread_p, &scan_cache, &root_hfid, oid_Root_class_oid, true, mvcc_snapshot) != NO_ERROR)
    {
      goto error;
    }

  class_oid.volid = root_hfid.vfid.volid;
  class_oid.pageid = NULL_PAGEID;
  class_oid.slotid = NULL_SLOTID;

  isvalid = DISK_VALID;
  while ((scan = heap_next (thread_p, &root_hfid, oid_Root_class_oid, &class_oid, &peek, &scan_cache, PEEK,
			    HEAP_RECDES_DONT_CONSUME_RAW_BYTES)) == S_SUCCESS)
    {
      classname = or_class_name (&peek);
      assert (classname != NULL);
      assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

      /*
       * Make sure that this class exists in classname_to_OID table and that
       * the OIDS matches
       */
      entry = (LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname);
      if (entry == NULL)
	{
	  isvalid = DISK_INVALID;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_CLASSNAME_TYPE3, 4, classname, class_oid.volid,
		  class_oid.pageid, class_oid.slotid);
	}
      else
	{
	  /* Are OIDs the same ? */
	  if (!OID_EQ (&class_oid, &entry->e_current.oid))
	    {
	      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_CLASSNAME_TYPE2, 7, classname,
		      entry->e_current.oid.volid, entry->e_current.oid.pageid, entry->e_current.oid.slotid,
		      class_oid.volid, class_oid.pageid, class_oid.slotid);
	      isvalid = DISK_INVALID;
	    }
	}
    }				/* while (...) */

  /* End the scan cursor */
  if (heap_scancache_end (thread_p, &scan_cache) != NO_ERROR || scan == S_ERROR)
    {
      isvalid = DISK_ERROR;
    }

  /*
   * CHECK 2: Same that check1 but from classname_to_OID to existance of class
   */
  (void) mht_map (locator_Mht_classnames, locator_check_class_on_heap, &isvalid);

  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return isvalid;

error:
  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

  return DISK_ERROR;
}

/*
 * Functions related to fetching and flushing
 */

/*
 * xlocator_assign_oid () - Assign a permanent oid
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap where the object will be stored
 *   perm_oid(in/out): Object identifier.. (set as a side effect)
 *   expected_length(in): Expected length of the object
 *   class_oid(in): The class of the instance
 *   classname(in): Optional... classname for classes
 *
 * Note: A permanent oid is assigned, the object associated with that
 *              OID is locked through the new OID. If the object is a class
 *              the classname to OID entry is updated to reflect the
 *              newly assigned OID.
 */
int
xlocator_assign_oid (THREAD_ENTRY * thread_p, const HFID * hfid, OID * perm_oid, int expected_length, OID * class_oid,
		     const char *classname)
{
  int error_code = NO_ERROR;

  if (heap_assign_address (thread_p, hfid, class_oid, perm_oid, expected_length) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (classname != NULL)
    {
      error_code = locator_permoid_class_name (thread_p, classname, perm_oid);
      assert (error_code == NO_ERROR);
    }

  return error_code;
}

/*
 * locator_get_heap_page_class () - read the class that a heap page names
 *
 * return          : DISK_VALID, DISK_INVALID when the page is deallocated or not a heap page, DISK_ERROR on error
 * thread_p (in)   : thread entry
 * vpid (in)       : page identifier
 * class_oid (out) : class in the chain of the page
 */
static DISK_ISVALID
locator_get_heap_page_class (THREAD_ENTRY * thread_p, const VPID * vpid, OID * class_oid)
{
  PAGE_PTR pgptr = NULL;

  /* The sector of a destroyed file is free until another file reserves it, and a debug build asserts on the fix of
   * a page in a free sector: pgbuf_fix_if_not_deallocated () looks at the sector first.
   * The caller fixes no other page: the latch can be unconditional. */
  if (pgbuf_fix_if_not_deallocated (thread_p, vpid, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH, &pgptr) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return DISK_ERROR;
    }
  if (pgptr == NULL)
    {
      /* deallocated */
      return DISK_INVALID;
    }

  if (pgbuf_get_page_ptype (thread_p, pgptr) != PAGE_HEAP)
    {
      pgbuf_unfix_and_init (thread_p, pgptr);
      return DISK_INVALID;
    }

  if (heap_get_class_oid_from_page (thread_p, pgptr, class_oid) != NO_ERROR)
    {
      pgbuf_unfix_and_init (thread_p, pgptr);
      ASSERT_ERROR ();
      return DISK_ERROR;
    }

  pgbuf_unfix_and_init (thread_p, pgptr);
  return DISK_VALID;
}

/*
 * locator_check_page_of_class () - check that a page is a page of the heap file of a class
 *
 * return          : DISK_VALID, DISK_INVALID when the page is not a page of the heap of the class, DISK_ERROR on error
 * thread_p (in)   : thread entry
 * vpid (in)       : page of an OID from the client
 * class_oid (in)  : class
 *
 * Note: the page is not fixed. Only the file tables of the heap tell whether the page is the heap's.
 *       The class of a valid page stays locked with SCH_S_LOCK. The root class is not locked: its heap is never
 *       destroyed.
 */
static DISK_ISVALID
locator_check_page_of_class (THREAD_ENTRY * thread_p, const VPID * vpid, const OID * class_oid)
{
  VPID class_vpid;
  PAGE_PTR pgptr;
  SPAGE_SLOT *slot_p;
  bool class_exists;
  HFID hfid;
  bool found = false;
  DISK_ISVALID valid;

  if (OID_IS_ROOTOID (class_oid))
    {
      /* the root heap is never destroyed: no lock */
      boot_find_root_heap (&hfid);
      return file_is_vpid_in_file (thread_p, &hfid.vfid, vpid);
    }

  /* TRUNCATE and DROP hold SCH_M_LOCK on the class until they commit. Under SCH_S_LOCK the class record and the
   * heap file read below are committed ones, and the heap is not destroyed before this transaction ends. */
  if (lock_object (thread_p, class_oid, oid_Root_class_oid, SCH_S_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
    {
      ASSERT_ERROR ();
      return DISK_ERROR;
    }

  /* the heap of a dropped class stays until it is reused (DONT_REUSE_OID). Look at the slot of the class with
   * spage_get_slot (): the other slot readers report a deleted slot as an unknown slot (assert_release).
   * The root heap does not reuse slots and never deallocates a page, so the page of a class OID is there. */
  VPID_GET_FROM_OID (&class_vpid, class_oid);
  pgptr = pgbuf_fix (thread_p, &class_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (pgptr == NULL)
    {
      ASSERT_ERROR ();
      valid = DISK_ERROR;
      goto end;
    }
  slot_p = spage_get_slot (pgptr, class_oid->slotid);
  class_exists = (slot_p != NULL && slot_p->record_type != REC_MARKDELETED
		  && slot_p->record_type != REC_DELETED_WILL_REUSE);
  pgbuf_unfix_and_init (thread_p, pgptr);
  if (!class_exists)
    {
      valid = DISK_INVALID;
      goto end;
    }

  if (heap_get_class_info (thread_p, class_oid, &hfid, NULL, &found) != NO_ERROR)
    {
      ASSERT_ERROR ();
      valid = DISK_ERROR;
      goto end;
    }
  if (!found)
    {
      valid = DISK_INVALID;
      goto end;
    }

  /* A destroyed heap leaves its page images on disk, and a file that reserves the sector keeps them until it
   * allocates the pages. The page may also have changed hands before the lock was granted. */
  valid = file_is_vpid_in_file (thread_p, &hfid.vfid, vpid);

end:
  if (valid != DISK_VALID)
    {
      /* No read follows. Give back this request of the lock, and a lock the transaction held before stays. */
      lock_unlock_object_donot_move_to_non2pl (thread_p, class_oid, oid_Root_class_oid, SCH_S_LOCK);
    }
  return valid;
}

/*
 * locator_check_client_oid () - check that an OID a client sent still names a heap page of a heap file
 *
 * return              : DISK_VALID, DISK_INVALID when the OID cannot name an object any more, DISK_ERROR on error
 * thread_p (in)       : thread entry
 * oid (in)            : OID from the client
 * class_oid_hint (in) : class of the object as the client knows it, NULL or a NULL OID when it does not
 *
 * Note: a client holds OIDs with no lock or latch, and TRUNCATE may destroy the heap file of such an OID meanwhile.
 *       The page may then be free, deallocated, or of another file. The requests that take an OID from a client
 *       check it here before they read the object.
 *       The class of a valid OID stays locked with SCH_S_LOCK until the transaction ends, so its heap stays for
 *       the read that follows.
 *       With no class from the client, an OID whose page another heap file took looks like an OID of that heap and
 *       passes the check.
 *       With a class from the client, the heap of that class is checked first and the page is not read. A page of
 *       that heap that is not a heap page (a file table page) passes then, pgbuf_ordered_fix () reports it, and
 *       locator_fetch_object () answers that the object does not exist.
 *       A page of another class is the error ER_HEAP_UNKNOWN_CLASS_OF_INSTANCE and not DISK_INVALID: the object may be
 *       alive, and the client would skip it as deleted.
 */
static DISK_ISVALID
locator_check_client_oid (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid_hint)
{
  VPID vpid;
  OID class_oid;
  DISK_ISVALID valid;

  if (HEAP_ISJUNK_OID (oid))
    {
      return DISK_INVALID;
    }

  VPID_GET_FROM_OID (&vpid, oid);

  if (class_oid_hint != NULL && !OID_IS_ROOTOID (class_oid_hint) && HEAP_ISJUNK_OID (class_oid_hint))
    {
      class_oid_hint = NULL;
    }
  if (class_oid_hint != NULL)
    {
      valid = locator_check_page_of_class (thread_p, &vpid, class_oid_hint);
      if (valid != DISK_INVALID)
	{
	  return valid;
	}
    }

  /* The sector check and the page read here only find the class. */
  valid = locator_get_heap_page_class (thread_p, &vpid, &class_oid);
  if (valid != DISK_VALID)
    {
      return valid;
    }
  if (class_oid_hint != NULL)
    {
      if (OID_EQ (&class_oid, class_oid_hint))
	{
	  /* checked above */
	  return DISK_INVALID;
	}
      /* the client would read and write the object of the other class as one of its class */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_CLASS_OF_INSTANCE, 3, OID_AS_ARGS (oid));
      return DISK_ERROR;
    }

  return locator_check_page_of_class (thread_p, &vpid, &class_oid);
}

/*
 * locator_find_lockset_missing_class_oids () - Find missing class oids
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   lockset(in): Request for finding missing classes
 *
 * Note: Find missing class oids in requested area.
 *              The function does not quit when an error is found if the value
 *              of lockset->quit_on_errors is false. In this case the
 *              object with the error is set to a NULL_OID. For example, when
 *              a class of an object does not exist.
 * Note: There must be enough space in the lockset area to define all
 *              missing classes.
 */
static int
locator_find_lockset_missing_class_oids (THREAD_ENTRY * thread_p, LC_LOCKSET * lockset)
{
  LC_LOCKSET_REQOBJ *reqobjs;	/* Description of one instance to fetch */
  LC_LOCKSET_CLASSOF *reqclasses;	/* Description of one class of a requested object */
  OID class_oid;		/* Uses to hold the class_oid when it is unknown */
  int i, j;
  int error_code = NO_ERROR;

  /* Locate array of objects and array of classes */

  reqobjs = lockset->objects;
  reqclasses = lockset->classes;

#if defined(CUBRID_DEBUG)
  i = (sizeof (*lockset) + (lockset->num_reqobjs * (sizeof (*reqclasses) + sizeof (*reqobjs))));

  if (lockset->length < i || lockset->classes != ((LC_LOCKSET_CLASSOF *) (lockset->mem + sizeof (*lockset)))
      || lockset->objects < ((LC_LOCKSET_REQOBJ *) (lockset->classes + lockset->num_reqobjs)))
    {
      er_log_debug (ARG_FILE_LINE,
		    "locator_find_lockset_missing_class_oids:  *** SYSTEM ERROR. Requesting area is incorrect,\n"
		    " either area is too small %d (expect at least %d),\n pointer to classes %p (expected %p), or\n"
		    " pointer to objects %p (expected >= %p) are incorrect\n", lockset->length, i, lockset->classes,
		    ((LC_LOCKSET_CLASSOF *) (lockset->mem + sizeof (*lockset))), lockset->objects,
		    ((LC_LOCKSET_REQOBJ *) (lockset->classes + lockset->num_reqobjs)));
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);

      error_code = ER_GENERIC_ERROR;
      goto error;
    }
#endif /* CUBRID_DEBUG */


  /*
   * All class identifiers of requested objects must be known. Find the ones
   * that the caller is unaware
   */

  for (i = 0; i < lockset->num_reqobjs; i++)
    {
      if (reqobjs[i].class_index != -1 || OID_ISNULL (&reqobjs[i].oid))
	{
	  continue;
	}
      /*
       * Caller does not know the class identifier of the requested object.
       * Get the class identifier from disk
       */
      if (heap_get_class_oid (thread_p, &reqobjs[i].oid, &class_oid) != S_SUCCESS)
	{
	  /*
	   * Unable to find the class of the object. Remove the object from
	   * the list of requested objects.
	   */
	  OID_SET_NULL (&reqobjs[i].oid);
	  if (lockset->quit_on_errors != false)
	    {
	      error_code = ER_FAILED;
	      goto error;
	    }
	  continue;
	}

      /*
       * Insert this class in the list of classes of requested objects.
       * Make sure that the class is not already present in the list.
       */

      for (j = 0; j < lockset->num_classes_of_reqobjs; j++)
	{
	  if (OID_EQ (&class_oid, &reqclasses[j].oid))
	    {
	      /* OID is already in the list */
	      reqobjs[i].class_index = j;
	      break;
	    }
	}
      if (j >= lockset->num_classes_of_reqobjs)
	{
	  /* OID is not in the list */
	  COPY_OID (&reqclasses[lockset->num_classes_of_reqobjs].oid, &class_oid);
	  reqclasses[lockset->num_classes_of_reqobjs].chn = CHN_UNKNOWN_ATCLIENT;
	  reqobjs[i].class_index = lockset->num_classes_of_reqobjs;
	  lockset->num_classes_of_reqobjs++;
	}
    }

error:
  return error_code;
}

int
locator_copyarea_add_fetch (const OID * class_oid, const OID * oid, const RECDES * recdes, int offset,
			    LC_COPYAREA_MANYOBJS * mobjs, LC_COPYAREA_ONEOBJ * obj, bool keeps_oos_stubs)
{
  /* These producers requested Expand. A non-root heap row must have no OOS
   * stubs left, including a copied temporary image with no external owner. */
  if (!OID_IS_ROOTOID (class_oid)
      && (!heap_recdes_has_valid_header (recdes) || (!keeps_oos_stubs && heap_recdes_contains_oos (recdes))))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_BAD_INLINE_HEADER, 3, OID_AS_ARGS (&oid_Null_oid));
      return ER_HEAP_OOS_BAD_INLINE_HEADER;
    }
  COPY_OID (&obj->class_oid, class_oid);
  COPY_OID (&obj->oid, oid);
  obj->flag = 0;
  obj->hfid = NULL_HFID;
  obj->length = recdes->length;
  obj->offset = offset;
  obj->operation = LC_FETCH;
  mobjs->num_objs++;
  return NO_ERROR;
}

/*
 * locator_copyarea_length_for_one_object () - Length of a fetch area that takes one object of the given length
 *   together with its descriptor
 *
 *   return: copy area length
 *   record_length(in): length of the object, as returned by S_DOESNT_FIT
 *
 * NOTE: locator_return_object_assign () needs room for both. An area that takes only the object answers
 *       S_DOESNT_FIT again, and the object is fetched a third time. For an OOS record, each fetch that fits
 *       reads its OOS chains.
 */
static int
locator_copyarea_length_for_one_object (int record_length)
{
  return (DB_ALIGN (record_length, MAX_ALIGNMENT) + (int) sizeof (LC_COPYAREA_ONEOBJ)
	  + (int) sizeof (LC_COPYAREA_MANYOBJS));
}

static SCAN_CODE
locator_return_object_assign (THREAD_ENTRY * thread_p, LOCATOR_RETURN_NXOBJ * assign, OID * class_oid, OID * oid,
			      int chn, int guess_chn, SCAN_CODE scan, int tran_index)
{
  int round_length;		/* Length of object rounded to integer alignment */

  switch (scan)
    {
    case S_SUCCESS:
      /*
       * The cached object was obsolete.
       */
      round_length = DB_ALIGN (assign->recdes.length, MAX_ALIGNMENT);
      if (assign->recdes.area_size < (round_length + (int) sizeof (*assign->obj)))
	{
	  assign->recdes.area_size -= (round_length + sizeof (*assign->obj));
	  scan = S_DOESNT_FIT;
	}
      else
	{
	  if (OID_IS_ROOTOID (class_oid))
	    {
	      if (tran_index == NULL_TRAN_INDEX)
		{
		  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
		}
	      (void) heap_chnguess_put (thread_p, oid, tran_index, or_chn (&assign->recdes));
	    }
	  if (locator_copyarea_add_fetch (class_oid, oid, &assign->recdes, assign->area_offset,
					  assign->mobjs, assign->obj) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  assign->obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (assign->obj);

#if !defined(NDEBUG)
	  /* suppress valgrind UMW error */
	  memset (assign->recdes.data + assign->recdes.length, 0,
		  MIN (round_length - assign->recdes.length, assign->recdes.area_size - assign->recdes.length));
#endif
	  assign->recdes.length = round_length;
	  assign->area_offset += round_length;
	  assign->recdes.data += round_length;
	  assign->recdes.area_size -= round_length + sizeof (*assign->obj);
	}

      break;

    case S_SUCCESS_CHN_UPTODATE:
      /*
       * the cached object was on the right state
       */
      scan = S_SUCCESS;

      if (guess_chn == CHN_UNKNOWN_ATCLIENT)
	{
	  if (assign->recdes.area_size < (int) sizeof (*assign->obj))
	    {
	      assign->recdes.area_size -= sizeof (*assign->obj);
	      scan = S_DOESNT_FIT;
	    }
	  else
	    {
	      assign->mobjs->num_objs++;

	      /* Indicate to the caller that the object does not exist any longer */
	      COPY_OID (&assign->obj->class_oid, class_oid);
	      COPY_OID (&assign->obj->oid, oid);
	      assign->obj->flag = 0;
	      assign->obj->hfid = NULL_HFID;
	      assign->obj->length = -chn;
	      assign->obj->offset = -1;
	      assign->obj->operation = LC_FETCH_VERIFY_CHN;
	      assign->obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (assign->obj);
	      assign->recdes.area_size -= sizeof (*assign->obj);
	    }
	}
      break;

    case S_DOESNT_EXIST:
      /*
       * The object does not exist
       */
      if (assign->recdes.area_size < (int) sizeof (*assign->obj))
	{
	  assign->recdes.area_size -= sizeof (*assign->obj);
	  scan = S_DOESNT_FIT;
	}
      else
	{
	  assign->mobjs->num_objs++;

	  /* Indicate to the caller that the object does not exist any longer */
	  COPY_OID (&assign->obj->class_oid, class_oid);
	  COPY_OID (&assign->obj->oid, oid);
	  assign->obj->flag = 0;
	  assign->obj->hfid = NULL_HFID;
	  assign->obj->length = -1;
	  assign->obj->offset = -1;
	  assign->obj->operation = LC_FETCH_DELETED;
	  assign->obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (assign->obj);
	  assign->recdes.area_size -= sizeof (*assign->obj);
	}

      break;

    default:
      break;

    }

  return scan;
}

/*
 * locator_lock_and_return_object () - Lock object, get its data and place it
 *				       in communication area.
 *
 * return : SCAN_CODE
 *              (Either of S_SUCCESS,
 *                         S_DOESNT_FIT,
 *                         S_DOESNT_EXIST,
 *                         S_ERROR)
 * thread_p (in)   : Thread entry.
 * assign (in/out) : Locator structure to store object data.
 * class_oid (in)  : Class OID.
 * oid (in)	   : Object OID.
 * chn (in)	   : Known object CHN (or NULL_CHN if not known).
 * lock_mode (in)  : Require lock on object.
 *
 * Note: The desired object is placed in the assigned return area when the
 *	 state of the object(chn) in the client workspace is different from
 *	 the one on disk. If the object does not fit in assigned return area,
 *	 the length of the object is returned as a negative value in the area
 *	 recdes length.
 */
static SCAN_CODE
locator_lock_and_return_object (THREAD_ENTRY * thread_p, LOCATOR_RETURN_NXOBJ * assign, OID * class_oid, OID * oid,
				int chn, LOCK lock_mode, SCAN_OPERATION_TYPE op_type)
{
  SCAN_CODE scan;		/* Scan return value for next operation */
  int guess_chn = chn;
  int tran_index = NULL_TRAN_INDEX;

  /*
   * The next object is placed in the assigned recdes area if the cached
   * object is obsolete and the object fits in the recdes
   */
  assert (oid != NULL);
  if (chn == CHN_UNKNOWN_ATCLIENT)
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      chn = heap_chnguess_get (thread_p, oid, tran_index);
    }

  /* Raw RECDES is shipped to the client via LC_COPYAREA and CS-mode clients cannot resolve inline
   * OOS OID slots, so expand them here (same rule as xlocator_fetch_all). An expansion that
   * outgrows the copy area returns S_DOESNT_FIT with the needed size as a negative recdes length,
   * which the callers' standard grow-and-retry protocol already handles. */
  scan = locator_get_object (thread_p, oid, class_oid, &assign->recdes, assign->ptr_scancache, op_type, lock_mode, COPY,
			     chn, HEAP_RECDES_CONSUME_RAW_BYTES);
  if (scan == S_ERROR || scan == S_SNAPSHOT_NOT_SATISFIED || scan == S_END || scan == S_DOESNT_EXIST)
    {
      return scan;
    }

  scan = locator_return_object_assign (thread_p, assign, class_oid, oid, chn, guess_chn, scan, tran_index);

  return scan;
}

/*
 * xlocator_fetch () - Lock and fetch an object, and prefetch some other objects
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in):
 *   oid(in): Object identifier of requested object
 *   chn(in): Cache coherence number of object
 *   lock(in): Lock to acquire before the object is fetched
 *   fetch_version_type(in): fetch version type
 *   initial_fetch_version_type(in): initial fetch version type
 *   class_oid(in): Class identifier of the object
 *   class_chn(in): Cache coherence number of the class of the object
 *   prefetching(in): true when prefetching of neighbors is desired
 *   fetch_area(in/out): Pointer to area where the objects are placed
                         (set to point to fetching area)
 *
 * Note: This function locks and fetches the object associated with the
 *              given oid. The object is only placed in the fetch area when
 *              the state of the object (chn) in the workspace (client) is
 *              different from the one on disk. The class along with several
 *              other neighbors of the object may also be included in the
 *              fetch area. It is up to the caller if the additional objects
 *              are cached. Fetch_area is set to NULL when there is an error
 *              or when there is not a need to send any object back since the
 *              cache coherent numbers were the same as those on disk. The
 *              caller must check the return value of the function to find out
 *              if there was any error.
 *       The returned fetch area should be freed by the caller.
 */
int
xlocator_fetch (THREAD_ENTRY * thread_p, OID * oid, int chn, LOCK lock,
		LC_FETCH_VERSION_TYPE fetch_version_type, LC_FETCH_VERSION_TYPE initial_fetch_version_type,
		OID * class_oid, int class_chn, int prefetching, LC_COPYAREA ** fetch_area)
{
  int error_code = NO_ERROR;

  /* the client holds the OID with no lock */
  switch (locator_check_client_oid (thread_p, oid, class_oid))
    {
    case DISK_VALID:
      break;
    case DISK_INVALID:
      *fetch_area = NULL;
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, OID_AS_ARGS (oid));
      return ER_HEAP_UNKNOWN_OBJECT;
    default:
      *fetch_area = NULL;
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  return locator_fetch_object (thread_p, oid, chn, lock, fetch_version_type, initial_fetch_version_type, class_oid,
			       class_chn, prefetching, fetch_area);
}

/*
 * locator_fetch_object () - xlocator_fetch () without the check of the OID (locator_check_client_oid), for a caller
 *			     that checked it already
 */
static int
locator_fetch_object (THREAD_ENTRY * thread_p, OID * oid, int chn, LOCK lock,
		      LC_FETCH_VERSION_TYPE fetch_version_type, LC_FETCH_VERSION_TYPE initial_fetch_version_type,
		      OID * class_oid, int class_chn, int prefetching, LC_COPYAREA ** fetch_area)
{
  OID tmp_oid;			/* Uses to hold the class_oid when it is not know by the caller */
  LC_COPYAREA_DESC prefetch_des;
  LOCATOR_RETURN_NXOBJ nxobj;	/* Description to return next obj */
  int copyarea_length;
  SCAN_CODE scan = S_ERROR;
  int error_code = NO_ERROR;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  MVCC_SNAPSHOT mvcc_snapshot_dirty;
  MVCC_SNAPSHOT mvcc_snapshot_catalog;
  bool catalog_read_holds_vacuum = false;
  SCAN_OPERATION_TYPE operation_type;
  OID *p_oid = oid;
  bool object_locked = false;
  int is_mvcc_disabled_class = -1;
  LOCK class_lock;
  /* We assume that the object have to be locked; after it is locked or we determine that this is not necessary,
   * object_need_locking will be set to false; */
  bool object_need_locking = true;
  bool skip_fetch_version_type_check = false;

  if (fetch_version_type == LC_FETCH_CURRENT_VERSION_NO_CHECK)
    {
      /* The purpose was to fetch the current version. Avoid checks. */
      fetch_version_type = LC_FETCH_CURRENT_VERSION;
      skip_fetch_version_type_check = true;
    }

  if (LC_FETCH_IS_MVCC_VERSION_NEEDED (initial_fetch_version_type)
      || initial_fetch_version_type == LC_FETCH_CATALOG_VERSION)
    {
      /* a version-consistent read needs no lock on the object */
      skip_fetch_version_type_check = true;
    }

  switch (fetch_version_type)
    {
    case LC_FETCH_MVCC_VERSION:
      mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
      if (mvcc_snapshot == NULL)
	{
	  error_code = er_errid ();
	  return (error_code == NO_ERROR ? ER_FAILED : error_code);
	}
      break;

    case LC_FETCH_DIRTY_VERSION:
      mvcc_snapshot_dirty.snapshot_fnc = mvcc_satisfies_dirty;
      mvcc_snapshot = &mvcc_snapshot_dirty;
      break;

    case LC_FETCH_CATALOG_VERSION:
      mvcc_snapshot = logtb_get_catalog_read_snapshot (thread_p, &mvcc_snapshot_catalog, &catalog_read_holds_vacuum);
      assert (mvcc_snapshot != NULL);
      if (mvcc_snapshot == NULL)
	{
	  /* a system transaction gets no catalog read snapshot; a NULL snapshot would mean
	   * LC_FETCH_CURRENT_VERSION. Read as LC_FETCH_DIRTY_VERSION does, the fetch of the other catalog rows */
	  assert (!catalog_read_holds_vacuum);
	  mvcc_snapshot_dirty.snapshot_fnc = mvcc_satisfies_dirty;
	  mvcc_snapshot = &mvcc_snapshot_dirty;
	}
      break;

    case LC_FETCH_CURRENT_VERSION:
      mvcc_snapshot = NULL;
      break;

    default:
      /* no usage at this point */
      assert (0);
      break;
    }

  /* Compute operation type */
  operation_type = locator_decide_operation_type (lock, fetch_version_type);

  if (class_oid == NULL)
    {
      /* The class_oid is not known by the caller. */
      class_oid = &tmp_oid;
      OID_SET_NULL (class_oid);
    }

#if !defined (NDEBUG)
  if (OID_ISNULL (class_oid))
    {
      /*
       * Caller does not know the class of the object. Get the class
       * identifier from disk
       */
      scan = heap_get_class_oid (thread_p, oid, class_oid);
      if (scan != S_SUCCESS)
	{
	  /* Unable to find the class of the object.. return */
	  *fetch_area = NULL;

	  error_code = ER_HEAP_UNKNOWN_OBJECT;
	  if (er_errid () != error_code)
	    {
	      /* error was not previously set; set error in order to have it returned to client */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error_code, 3, oid->volid, oid->pageid, oid->slotid);
	    }
	  if (catalog_read_holds_vacuum)
	    {
	      logtb_release_catalog_read_snapshot (thread_p, &mvcc_snapshot_catalog);
	    }
	  return error_code;
	}
    }

  assert (!OID_ISNULL (class_oid));

  /* Current version or dirty version for instance with NULL_LOCK is allowed only if the transaction already has a
   * lock. This means that is not necessary to request the lock again. */
  assert (skip_fetch_version_type_check || (OID_EQ (class_oid, oid_Root_class_oid))
	  || ((lock != NULL_LOCK)
	      || (lock_get_object_lock (oid, class_oid) != NULL_LOCK)
	      || ((class_lock = lock_get_object_lock (class_oid, oid_Root_class_oid)) == S_LOCK
		  || class_lock >= SIX_LOCK)
	      || ((class_lock = lock_get_object_lock (oid_Root_class_oid, NULL)) == S_LOCK || class_lock >= SIX_LOCK)));

  /* LC_FETCH_CURRENT_VERSION should be used for classes only */
  assert (fetch_version_type != LC_FETCH_CURRENT_VERSION || OID_IS_ROOTOID (class_oid));
#endif /* DEBUG */

  /*
   * Lock and fetch the object.
   */

  /* Assume that the needed object can fit in one page */
  copyarea_length = DB_PAGESIZE;

  error_code = heap_scancache_start (thread_p, &nxobj.area_scancache, NULL, NULL, false, mvcc_snapshot);
  if (error_code != NO_ERROR)
    {
      nxobj.mobjs = NULL;
      error_code = ER_FAILED;
      goto error;
    }
  nxobj.ptr_scancache = &nxobj.area_scancache;

  while (true)
    {
      nxobj.comm_area = *fetch_area = locator_allocate_copy_area_by_length (copyarea_length);
      if (nxobj.comm_area == NULL)
	{
	  heap_scancache_end (thread_p, &nxobj.area_scancache);
	  nxobj.mobjs = NULL;
	  error_code = ER_FAILED;
	  goto error;
	}

      nxobj.mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (nxobj.comm_area);
      nxobj.obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (nxobj.mobjs);
      LC_RECDES_IN_COPYAREA (nxobj.comm_area, &nxobj.recdes);
      nxobj.area_offset = 0;
      nxobj.mobjs->num_objs = 0;

      /* Get the interested object first */
      scan = locator_lock_and_return_object (thread_p, &nxobj, class_oid, p_oid, chn,
					     object_need_locking ? lock : NULL_LOCK, operation_type);
      if (scan == S_SUCCESS)
	{
	  if (object_need_locking)
	    {
	      object_need_locking = false;
	      is_mvcc_disabled_class = mvcc_is_mvcc_disabled_class (class_oid) ? 1 : 0;
	      if (is_mvcc_disabled_class == 1)
		{
		  if (lock > NULL_LOCK)
		    {
		      /* Non-MVCC: Always lock object */
		      object_locked = true;
		    }
		}
	      else if (lock == X_LOCK)
		{
		  /* MVCC X_LOCK: Need exclusive lock on object. Get MVCC object version for delete/update. */
		  object_locked = true;
		}
	      else if (operation_type == S_SELECT_WITH_LOCK)
		{
		  /* MVCC S_SELECT_WITH_LOCK: We need to read and lock last object version found with satisfy dirty
		   * rules. This object must be also locked. */
		  object_locked = true;
		}
	    }
	  break;
	}

      if (scan == S_ERROR && er_errid () == ER_PB_ORDERED_NO_HEAP)
	{
	  /* The check of an OID that came with its class does not read the page of the OID. A page that vacuum
	   * deallocated may be a file table page of the same heap now: the object does not exist any more. */
	  er_clear ();
	  scan = S_DOESNT_EXIST;
	}

      /* Get the real length of current fetch/copy area */
      copyarea_length = nxobj.comm_area->length;
      locator_free_copy_area (nxobj.comm_area);

      /*
       * If the object does not fit even when the copy area seems to be
       * large enough, increase the copy area by at least one page size.
       */
      if (scan == S_DOESNT_EXIST || scan == S_SNAPSHOT_NOT_SATISFIED)
	{
	  heap_scancache_end (thread_p, &nxobj.area_scancache);
	  nxobj.comm_area = *fetch_area = NULL;
	  error_code = ER_HEAP_UNKNOWN_OBJECT;
	  if (er_errid () != error_code)
	    {
	      /* error was not previously set; set error in order to have it returned to client */
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error_code, 3, oid->volid, oid->pageid, oid->slotid);
	    }
	  goto error;
	}
      else if (scan != S_DOESNT_FIT)
	{
	  heap_scancache_end (thread_p, &nxobj.area_scancache);
	  nxobj.comm_area = *fetch_area = NULL;
	  error_code = ER_FAILED;
	  goto error;
	}

      if ((-nxobj.recdes.length) > copyarea_length)
	{
	  copyarea_length = locator_copyarea_length_for_one_object (-nxobj.recdes.length);
	}
      else
	{
	  copyarea_length += DB_PAGESIZE;
	}
    }

  /*
   * Then, get the interested class, if given class coherency number is not
   * current.
   */
  scan = locator_lock_and_return_object (thread_p, &nxobj, oid_Root_class_oid, class_oid, class_chn, NULL_LOCK,
					 S_SELECT);
  if (scan == S_SUCCESS && nxobj.mobjs->num_objs == 2)
    {
      LC_COPYAREA_ONEOBJ *first, *second;
      LC_COPYAREA_ONEOBJ save;
      /*
       * It is better if the class is cached first, so swap the
       * description. The object was stored first because it has
       * priority of retrieval, however, if both the object and its
       * class fits, the class should go first for performance reasons
       */

      /* Save the object information, then move the class information */
      first = LC_START_ONEOBJ_PTR_IN_COPYAREA (nxobj.mobjs);
      second = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (first);

      /* Swap the values */
      save = *first;
      *first = *second;
      *second = save;
    }

  error_code = heap_scancache_end (thread_p, &nxobj.area_scancache);
  if (error_code != NO_ERROR)
    {
      locator_free_copy_area (nxobj.comm_area);
      *fetch_area = NULL;
      error_code = ER_FAILED;
      goto error;
    }
  nxobj.ptr_scancache = NULL;


  prefetch_des.mobjs = nxobj.mobjs;
  prefetch_des.obj = &nxobj.obj;

  prefetch_des.offset = &nxobj.area_offset;
  prefetch_des.recdes = &nxobj.recdes;

  /*
   * Find any decache notifications and prefetch any neighbors of the
   * instance
   */

  lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
  if (prefetching && nxobj.mobjs->num_objs > 0)
    {
      error_code = heap_prefetch (thread_p, class_oid, oid, &prefetch_des);
    }

  if (nxobj.mobjs->num_objs == 0)
    {
      /*
       * Don't need to send anything. The cache coherency numbers were
       * identical. Deallocate the area and return without failure
       */
      locator_free_copy_area (nxobj.comm_area);
      *fetch_area = NULL;
    }

error:
  if (catalog_read_holds_vacuum)
    {
      logtb_release_catalog_read_snapshot (thread_p, &mvcc_snapshot_catalog);
    }
  if (lock != NULL_LOCK)
    {
      if (error_code != NO_ERROR)
	{
	  if (object_locked)
	    {
	      lock_unlock_object_donot_move_to_non2pl (thread_p, p_oid, class_oid, lock);
	    }
	}
      else if (is_mvcc_disabled_class == 1 || (is_mvcc_disabled_class == -1 && mvcc_is_mvcc_disabled_class (class_oid)))
	{
	  if (lock <= S_LOCK)
	    {
	      assert (object_locked);
	      lock_unlock_object (thread_p, p_oid, class_oid, lock, false);
	    }
	}
    }

  return error_code;
}

/*
 * xlocator_get_class () - Lock and fetch the class of an instance, and prefetch
 *                    given instance and some other instances of class
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   class_oid(in/out): Class identifier of the object. (It is set as a side
 *                 effect when its initial value is a null OID)
 *   class_chn(in): Cache coherence number of the class of the object
 *   oid(in): Object identifier of the instance of the desired class
 *   lock(in): Lock to acquire before the class is acquired/fetched
 *                 Note that the lock is for the class.
 *   prefetching(in): true when pretching of neighbors is desired
 *   fetch_area(in/out): Pointer to area where the objects are placed (set to
 *                 point to fetching area)
 *
 * Note: This function locks and fetches the class of the given
 *              instance. The class is only placed in a communication copy
 *              area when the state of the class (class_chn) in the workspace
 *              (client) is different from the one on disk. Other neighbors of
 *              the class are included in the copy_area. It is up to the
 *              caller if the additional classes are cached.  Fetch_area is
 *              set to NULL when there is an error or when there is not a need
 *              to send any object back since the cache coherent numbers were
 *              the same as those on disk. The caller must check the return
 *              value of the function to find out if there was any error.
 *
 * Note: The returned fetch area should be freed by the caller.
 */
int
xlocator_get_class (THREAD_ENTRY * thread_p, OID * class_oid, int class_chn, const OID * oid, LOCK lock,
		    int prefetching, LC_COPYAREA ** fetch_area)
{
  int error_code;

  if (OID_ISNULL (class_oid))
    {
      /* the client holds the OID with no lock */
      switch (locator_check_client_oid (thread_p, oid, NULL))
	{
	case DISK_VALID:
	  break;
	case DISK_INVALID:
	  *fetch_area = NULL;
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, OID_AS_ARGS (oid));
	  return ER_HEAP_UNKNOWN_OBJECT;
	default:
	  *fetch_area = NULL;
	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}

      /*
       * Caller does not know the class of the object. Get the class identifier
       * from disk
       */
      if (heap_get_class_oid (thread_p, oid, class_oid) != S_SUCCESS)
	{
	  /*
	   * Unable to find out the class identifier.
	   */
	  ASSERT_ERROR_AND_SET (error_code);
	  *fetch_area = NULL;
	  return error_code;
	}
    }

  /* Now acquired the desired lock */
  if (lock != NULL_LOCK)
    {
      /* Now acquired the desired lock */
      if (lock_object (thread_p, class_oid, oid_Root_class_oid, lock, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  /*
	   * Unable to acquired lock
	   */
	  *fetch_area = NULL;
	  return ER_FAILED;
	}
    }

  /*
   * Now fetch the class, the instance and optionally prefetch some
   * neighbors of the instance. No need to get the last version for class.
   */

  error_code =
    xlocator_fetch (thread_p, class_oid, class_chn, NULL_LOCK, LC_FETCH_CURRENT_VERSION, LC_FETCH_CURRENT_VERSION,
		    oid_Root_class_oid, -1, prefetching, fetch_area);

  if (error_code != NO_ERROR && lock != NULL_LOCK)
    {
      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, lock, false);
    }

  return error_code;
}

/*
 * locator_fetch_all_next () - the next row xlocator_fetch_all () copies: in file order when a file-order walk is
 *				given, along the page links otherwise
 */
static SCAN_CODE
locator_fetch_all_next (THREAD_ENTRY * thread_p, const HFID * hfid, HEAP_FILE_ORDER_SCAN * file_order_scan,
			OID * class_oid, OID * oid, RECDES * recdes, HEAP_SCANCACHE * scan_cache,
			HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy)
{
  if (file_order_scan != NULL)
    {
      return heap_file_order_scan_next (thread_p, file_order_scan, class_oid, oid, recdes, scan_cache, COPY,
					recdes_consumption_policy);
    }

  return heap_next (thread_p, hfid, class_oid, oid, recdes, scan_cache, COPY, recdes_consumption_policy);
}

/*
 * xlocator_fetch_all () - Fetch all instances of a class
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap file where the instances of the class are placed
 *   lock(in): Lock to acquired (Set as a side effect to NULL_LOCKID)
 *   fetch_version_type(in): fetch version type
 *   class_oid(in): Class identifier of the instances to fetch
 *   nobjects(out): Total number of objects to fetch.
 *   nfetched(out): Current number of object fetched.
 *   last_oid(out): Object identifier of last fetched object
 *   fetch_area(in/out): Pointer to area where the objects are placed
 *   request_pages(in): the pages' worth of objects to fetch at once
 *   in_file_order(in): unloaddb asks for the rows in file order (heap_file_order_scan_start ())
 *   read_ahead_sectors(in): in file order, the upper bound of the read-ahead distance in sectors; 0 gives no hints
 *   keep_oos_locators(in): copy the stored OOS stubs instead of expanding them (compactdb)
 *
 * Note: in file order, the heap's sectors are taken once per class and kept in the transaction descriptor until
 *	 the class is done (heap_file_order_cache_get ()); each call goes on from last_oid, so the walk's position
 *	 stays with the client.  The order is the file's only for the MVCC version of a class with
 *	 snapshots; any other fetch follows the page links.  The split of the fetchers of unloaddb
 *	 --fetcher-count (the thread's _unload_cnt_parallel_process) then splits the sectors instead of the pages, so
 *	 each fetcher fixes only its own pages.
 */
int
xlocator_fetch_all (THREAD_ENTRY * thread_p, const HFID * hfid, LOCK * lock, LC_FETCH_VERSION_TYPE fetch_version_type,
		    OID * class_oid, int *nobjects, int *nfetched, OID * last_oid, LC_COPYAREA ** fetch_area,
		    int request_pages, bool in_file_order, int read_ahead_sectors, bool keep_oos_locators)
{
  HEAP_FILE_ORDER_SCAN file_order_scan;
  LOG_TDES *tdes = NULL;	/* keeps the sectors of a file-order walk between calls */
  LC_COPYAREA_DESC prefetch_des;	/* Descriptor for decache of objects related to transaction isolation level */
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for insertion */
  int offset;			/* Place to store next object in area */
  int round_length;		/* Length of object rounded to integer alignment */
  int copyarea_length;
  OID oid;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  int error_code = NO_ERROR;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  MVCC_SNAPSHOT mvcc_snapshot_dirty;

  assert (lock != NULL);
  if (OID_ISNULL (last_oid))
    {
      /* FIRST TIME. */

      /* Obtain the desired lock for the class scan */
      if (*lock != NULL_LOCK
	  && lock_object (thread_p, class_oid, oid_Root_class_oid, *lock, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  /*
	   * Unable to acquired lock
	   */
	  *fetch_area = NULL;
	  *lock = NULL_LOCK;
	  *nobjects = -1;
	  *nfetched = -1;

	  error_code = ER_FAILED;
	  goto error;
	}

      /* Get statistics */
      last_oid->volid = hfid->vfid.volid;
      last_oid->pageid = NULL_PAGEID;
      last_oid->slotid = NULL_SLOTID;
      /* Estimate the number of objects to be fetched */
      *nobjects = heap_estimate_num_objects (thread_p, hfid);
      *nfetched = 0;
      if (*nobjects == -1)
	{
	  if (*lock != NULL_LOCK)
	    {
	      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	    }
	  *fetch_area = NULL;
	  error_code = ER_FAILED;
	  goto error;
	}
    }

  switch (fetch_version_type)
    {
    case LC_FETCH_MVCC_VERSION:
      mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
      if (mvcc_snapshot == NULL)
	{
	  error_code = er_errid ();
	  if (error_code == NO_ERROR)
	    {
	      error_code = ER_FAILED;
	    }
	  goto error;
	}
      if (in_file_order && mvcc_is_mvcc_disabled_class (class_oid))
	{
	  in_file_order = false;
	}
      break;

    case LC_FETCH_DIRTY_VERSION:
      mvcc_snapshot_dirty.snapshot_fnc = mvcc_satisfies_dirty;
      mvcc_snapshot = &mvcc_snapshot_dirty;
      /* file order needs the snapshot taken before the sectors; a dirty read has none (and no build_serial) */
      in_file_order = false;
      break;

    case LC_FETCH_CURRENT_VERSION:
      mvcc_snapshot = NULL;
      /* unloaddb --latest-image: no snapshot, so the page links */
      in_file_order = false;
      break;

    default:
      assert (0);
      in_file_order = false;
    }

  /* Set OID to last fetched object */
  COPY_OID (&oid, last_oid);

  /* Start a scan cursor for getting several classes */
  error_code = heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, true, mvcc_snapshot);
  if (error_code != NO_ERROR)
    {
      if (*lock != NULL_LOCK)
	{
	  lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	}
      *fetch_area = NULL;

      goto error;
    }

  if (in_file_order)
    {
      int nparts = 1;
      int part = 0;

      assert (fetch_version_type == LC_FETCH_MVCC_VERSION && mvcc_snapshot != NULL);

      if (thread_p->_unload_cnt_parallel_process > 1)
	{
	  nparts = thread_p->_unload_cnt_parallel_process;
	  part = thread_p->_unload_parallel_process_idx;
	}

      tdes = LOG_FIND_CURRENT_TDES (thread_p);
      assert (tdes != NULL);
      error_code =
	heap_file_order_cache_get (thread_p, &tdes->file_order_cache, tdes->trid, mvcc_snapshot->build_serial,
				   class_oid, hfid);
      if (error_code == NO_ERROR)
	{
	  read_ahead_sectors = MAX (MIN (read_ahead_sectors, LC_FETCH_READ_AHEAD_MAX_SECTORS), 0);
	  heap_file_order_scan_start (hfid, tdes->file_order_cache, nparts, part, last_oid, read_ahead_sectors,
				      &file_order_scan);
	}
      else
	{
	  heap_file_order_cache_free (&tdes->file_order_cache);
	  (void) heap_scancache_end (thread_p, &scan_cache);
	  if (*lock != NULL_LOCK)
	    {
	      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	    }
	  *fetch_area = NULL;
	  *nobjects = *nfetched = -1;

	  goto error;
	}
    }

  /* Assume that the next object can fit in one page */
  copyarea_length = DB_PAGESIZE;

  if (request_pages > 1)
    {
      copyarea_length *= request_pages;	/* reset multiple pages size */
    }

  while (true)
    {
      *fetch_area = locator_allocate_copy_area_by_length (copyarea_length);
      if (*fetch_area == NULL)
	{
	  (void) heap_scancache_end (thread_p, &scan_cache);
	  if (*lock != NULL_LOCK)
	    {
	      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	    }

	  error_code = ER_FAILED;
	  goto error;
	}

      mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (*fetch_area);
      LC_RECDES_IN_COPYAREA (*fetch_area, &recdes);
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
      mobjs->num_objs = 0;
      offset = 0;

      /* compactdb asks for the stored inline OOS stubs, to write the record back unchanged.  Everyone else,
       * unloaddb included, needs the values inline (an internal LOB as its locator text), because a CS-mode
       * client cannot resolve an inline OOS slot on its own. */
      while ((scan = locator_fetch_all_next (thread_p, hfid, in_file_order ? &file_order_scan : NULL, class_oid, &oid,
					     &recdes, &scan_cache,
					     keep_oos_locators ? HEAP_RECDES_DONT_CONSUME_RAW_BYTES
					     : HEAP_RECDES_CONSUME_RAW_BYTES)) == S_SUCCESS)
	{
	  if (locator_copyarea_add_fetch (class_oid, &oid, &recdes, offset, mobjs, obj, keep_oos_locators) != NO_ERROR)
	    {
	      scan = S_ERROR;
	      break;
	    }
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	  round_length = DB_ALIGN (recdes.length, MAX_ALIGNMENT);
#if !defined(NDEBUG)
	  /* suppress valgrind UMW error */
	  memset (recdes.data + recdes.length, 0, MIN (round_length - recdes.length, recdes.area_size - recdes.length));
#endif
	  offset += round_length;
	  recdes.data += round_length;
	  recdes.area_size -= round_length + sizeof (*obj);

	  if (mobjs->num_objs == DB_INT32_MAX)
	    {
	      /* Prevent overflow */
	      break;
	    }
	}

      if (scan != S_DOESNT_FIT || mobjs->num_objs > 0)
	{
	  break;
	}
      /*
       * The first object does not fit into given copy area
       * Get a larger area
       */

      /* Get the real length of current fetch/copy area */
      copyarea_length = (*fetch_area)->length;
      locator_free_copy_area (*fetch_area);

      /*
       * If the object does not fit even when the copy area seems to be
       * large enough, increase the copy area by at least one page size.
       */

      if ((-recdes.length) > copyarea_length)
	{
	  copyarea_length = DB_ALIGN (-recdes.length, MAX_ALIGNMENT) + sizeof (*mobjs);
	}
      else
	{
	  copyarea_length += DB_PAGESIZE;
	}
    }

  if (scan == S_END)
    {
      /*
       * This is the end of the loop. Indicate the caller that no more calls
       * are needed by setting nobjects and nfetched to the same value.
       */
      error_code = heap_scancache_end (thread_p, &scan_cache);
      if (error_code != NO_ERROR)
	{
	  locator_free_copy_area (*fetch_area);
	  *fetch_area = NULL;
	  if (*lock != NULL_LOCK)
	    {
	      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	    }
	  *nobjects = *nfetched = -1;

	  goto error;
	}

      *nfetched += mobjs->num_objs;
      *nobjects = *nfetched;
      OID_SET_NULL (last_oid);
      if (*lock != NULL_LOCK)
	{
	  lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	}
    }
  else if (scan == S_ERROR)
    {
      /* There was an error.. */
      (void) heap_scancache_end (thread_p, &scan_cache);

      locator_free_copy_area (*fetch_area);
      *fetch_area = NULL;
      if (*lock != NULL_LOCK)
	{
	  lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *lock, false);
	}
      *nobjects = *nfetched = -1;

      error_code = ER_FAILED;
      goto error;
    }
  else if (mobjs->num_objs != 0)
    {
      heap_scancache_end_when_scan_will_resume (thread_p, &scan_cache);
      /* Set the last_oid.. and the number of fetched objects */
      /* obj stays at the free slot: lock_notify_isolation_incons () below appends there */
      COPY_OID (last_oid, &LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj)->oid);
      *nfetched += mobjs->num_objs;
      /*
       * If the guess on the number of objects to fetch was low, reset the
       * value, so that the caller continue to call us until the end of the
       * scan
       */
      if (*nobjects <= *nfetched)
	{
	  *nobjects = *nfetched + 10;
	}
    }
  else
    {
      error_code = heap_scancache_end (thread_p, &scan_cache);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }

  if (*fetch_area != NULL)
    {
      prefetch_des.mobjs = mobjs;
      prefetch_des.obj = &obj;
      prefetch_des.offset = &offset;
      prefetch_des.recdes = &recdes;
      lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
    }

error:
  if (tdes != NULL && (error_code != NO_ERROR || OID_ISNULL (last_oid)))
    {
      /* the class is done, or the walk failed: the next call starts over */
      heap_file_order_cache_free (&tdes->file_order_cache);
    }
  return error_code;
}

/*
 * xlocator_fetch_lockset () - Lock and fetch many objects
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   lockset(in/out): Request for finding missing classes and the lock
 *		      requested objects (Set as a side effect).
 *   fetch_area(in/out): Pointer to area where the objects are placed
 *
 */
int
xlocator_fetch_lockset (THREAD_ENTRY * thread_p, LC_LOCKSET * lockset, LC_COPYAREA ** fetch_area)
{
  LC_COPYAREA_DESC prefetch_des;	/* Descriptor for decache of objects related to transaction isolation level */
  LOCATOR_RETURN_NXOBJ nxobj;	/* Description to return next obj */
  struct lc_lockset_reqobj *reqobjs;	/* Description of requested objects */
  struct lc_lockset_classof *reqclasses;	/* Description of classes of requested objects. */
  int copyarea_length;
  SCAN_CODE scan = S_SUCCESS;
  int i, j;
  int error_code = NO_ERROR;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      error_code = er_errid ();
      return (error_code == NO_ERROR ? ER_FAILED : error_code);
    }

  *fetch_area = NULL;

  reqobjs = lockset->objects;
  reqclasses = lockset->classes;

  if (lockset->num_reqobjs_processed == -1)
    {
      /*
       * FIRST CALL.
       * Initialize num of object processed.
       * Make sure that all classes are known and lock the classes and objects
       */
      lockset->num_reqobjs_processed = 0;
      lockset->num_classes_of_reqobjs_processed = 0;

      error_code = locator_find_lockset_missing_class_oids (thread_p, lockset);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }

  /* Start a scan cursor for getting several classes */
  error_code = heap_scancache_start (thread_p, &nxobj.area_scancache, NULL, NULL, true, NULL);
  if (error_code != NO_ERROR)
    {
      lock_unlock_objects_lock_set (thread_p, lockset);
      goto error;
    }
  nxobj.ptr_scancache = &nxobj.area_scancache;

  /*
   * Assume that there are not any objects larger than one page. If there are
   * the number of pages is fixed later.
   */

  copyarea_length = DB_PAGESIZE;

  nxobj.mobjs = NULL;
  nxobj.comm_area = NULL;

  while (scan == S_SUCCESS
	 && ((lockset->num_classes_of_reqobjs_processed < lockset->num_classes_of_reqobjs)
	     || (lockset->num_reqobjs_processed < lockset->num_reqobjs)))
    {
      nxobj.comm_area = locator_allocate_copy_area_by_length (copyarea_length);
      if (nxobj.comm_area == NULL)
	{
	  (void) heap_scancache_end (thread_p, &nxobj.area_scancache);
	  lock_unlock_objects_lock_set (thread_p, lockset);
	  error_code = ER_FAILED;
	  goto error;
	}

      nxobj.mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (nxobj.comm_area);
      nxobj.obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (nxobj.mobjs);
      LC_RECDES_IN_COPYAREA (nxobj.comm_area, &nxobj.recdes);
      nxobj.area_offset = 0;
      nxobj.mobjs->num_objs = 0;

      /*
       * CLASSES
       * Place the classes on the communication area, don't place those classes
       * with correct chns.
       */

      for (i = lockset->num_classes_of_reqobjs_processed; scan == S_SUCCESS && i < lockset->num_classes_of_reqobjs; i++)
	{
	  if (OID_ISNULL (&reqclasses[i].oid))
	    {
	      lockset->num_classes_of_reqobjs_processed++;
	      continue;
	    }
	  if (OID_ISTEMP (&reqclasses[i].oid))
	    {
	      lockset->num_classes_of_reqobjs_processed++;
	      continue;
	    }
	  scan =
	    locator_lock_and_return_object (thread_p, &nxobj, oid_Root_class_oid, &reqclasses[i].oid, reqclasses[i].chn,
					    lockset->reqobj_class_lock, S_SELECT);
	  if (scan == S_SUCCESS)
	    {
	      lockset->num_classes_of_reqobjs_processed++;
	    }
	  else if (scan == S_DOESNT_FIT && nxobj.mobjs->num_objs == 0)
	    {
	      /*
	       * The first object does not fit into given copy area
	       * Get a larger area
	       */

	      /* Get the real length of current fetch/copy area */

	      copyarea_length = nxobj.comm_area->length;

	      /*
	       * If the object does not fit even when the copy area seems
	       * to be large enough, increase the copy area by at least one
	       * page size.
	       */

	      if ((-nxobj.recdes.length) > copyarea_length)
		{
		  copyarea_length = locator_copyarea_length_for_one_object (-nxobj.recdes.length);
		}
	      else
		{
		  copyarea_length += DB_PAGESIZE;
		}

	      locator_free_copy_area (nxobj.comm_area);
	      scan = S_SUCCESS;
	      break;		/* finish the for */
	    }
	  else if (scan != S_DOESNT_FIT && (scan == S_DOESNT_EXIST || lockset->quit_on_errors == false))
	    {
	      OID_SET_NULL (&reqclasses[i].oid);
	      lockset->num_classes_of_reqobjs_processed += 1;
	      scan = S_SUCCESS;
	    }
	  else
	    {
	      break;		/* Quit on errors */
	    }
	}

      if (i >= lockset->num_classes_of_reqobjs)
	{
	  /*
	   * DONE WITH CLASSES... NOW START WITH INSTANCES
	   * Place the instances in the fetching area, don't place those
	   * instances with correct chns or when they have been placed through
	   * the class array
	   */

	  for (i = lockset->num_reqobjs_processed; scan == S_SUCCESS && i < lockset->num_reqobjs; i++)
	    {
	      if (OID_ISNULL (&reqobjs[i].oid) || OID_ISTEMP (&reqobjs[i].oid) || reqobjs[i].class_index == -1
		  || OID_ISNULL (&reqclasses[reqobjs[i].class_index].oid))
		{
		  lockset->num_reqobjs_processed += 1;
		  continue;
		}

	      if (OID_IS_ROOTOID (&reqclasses[reqobjs[i].class_index].oid))
		{
		  /*
		   * The requested object is a class. If this object is a class
		   * of other requested objects, the object has already been
		   * processed in the previous class iteration
		   */
		  for (j = 0; j < lockset->num_classes_of_reqobjs; j++)
		    {
		      if (OID_EQ (&reqobjs[i].oid, &reqclasses[j].oid))
			{
			  /* It has already been processed */
			  lockset->num_reqobjs_processed += 1;
			  break;
			}
		    }
		  if (j < lockset->num_classes_of_reqobjs)
		    {
		      continue;
		    }
		  nxobj.ptr_scancache->mvcc_snapshot = NULL;
		}
	      else
		{
		  nxobj.ptr_scancache->mvcc_snapshot = mvcc_snapshot;
		}

	      /* Now return the object */
	      scan = locator_lock_and_return_object (thread_p, &nxobj, &reqclasses[reqobjs[i].class_index].oid,
						     &reqobjs[i].oid, reqobjs[i].chn, lockset->reqobj_inst_lock,
						     S_SELECT);
	      if (scan == S_SUCCESS)
		{
		  lockset->num_reqobjs_processed++;
		  continue;
		}

	      if (scan == S_DOESNT_FIT && nxobj.mobjs->num_objs == 0)
		{
		  /*
		   * The first object does not fit into given copy area
		   * Get a larger area
		   */

		  /* Get the real length of current fetch/copy area */

		  copyarea_length = nxobj.comm_area->length;

		  /*
		   * If the object does not fit even when the copy area
		   * seems to be large enough, increase the copy area by at
		   * least one page size.
		   */

		  if ((-nxobj.recdes.length) > copyarea_length)
		    {
		      copyarea_length = locator_copyarea_length_for_one_object (-nxobj.recdes.length);
		    }
		  else
		    {
		      copyarea_length += DB_PAGESIZE;
		    }

		  locator_free_copy_area (nxobj.comm_area);
		  scan = S_SUCCESS;
		  break;	/* finish the for */
		}
	      else if (scan != S_DOESNT_FIT && (scan == S_DOESNT_EXIST || lockset->quit_on_errors == false))
		{
		  OID_SET_NULL (&reqobjs[i].oid);
		  lockset->num_reqobjs_processed += 1;
		  scan = S_SUCCESS;
		}
	    }
	}
    }

  /* End the scan cursor */
  error_code = heap_scancache_end (thread_p, &nxobj.area_scancache);
  if (error_code != NO_ERROR)
    {
      /* There was an error.. */
      if (nxobj.mobjs != NULL)
	{
	  locator_free_copy_area (nxobj.comm_area);
	}
      lock_unlock_objects_lock_set (thread_p, lockset);
      goto error;
    }

  if (scan == S_ERROR)
    {
      /* There was an error.. */
      if (nxobj.mobjs != NULL)
	{
	  locator_free_copy_area (nxobj.comm_area);
	}
      lock_unlock_objects_lock_set (thread_p, lockset);
      error_code = ER_FAILED;
      goto error;
    }
  else if (nxobj.mobjs != NULL && nxobj.mobjs->num_objs == 0)
    {
      locator_free_copy_area (nxobj.comm_area);
    }
  else
    {
      *fetch_area = nxobj.comm_area;
    }

  if (*fetch_area != NULL)
    {
      prefetch_des.mobjs = nxobj.mobjs;
      prefetch_des.obj = &nxobj.obj;
      prefetch_des.offset = &nxobj.area_offset;
      prefetch_des.recdes = &nxobj.recdes;
      lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
    }

  if ((lockset->num_classes_of_reqobjs_processed >= lockset->num_classes_of_reqobjs)
      && lockset->num_reqobjs_processed >= lockset->num_reqobjs)
    {
      lock_unlock_objects_lock_set (thread_p, lockset);
    }

error:
  return error_code;
}

/*
 * locator_all_reference_lockset () - Find all objects referenced by given object
 *
 * return: LC_LOCKSET * or NULL (in case of error)
 *
 *   oid(in): The desired object.
 *   prune_level(in): Get references up to this level. If the value is <= 0
 *                     means up to an infinite level (i.e., all references).
 *   inst_lock(in): Indicate this lock in the request area for objects that
 *                     are instances.
 *   class_lock(in): Indicate this lock in the request area for objects that
 *                     are classes.
 *   quit_on_errors(in): Quit when an error is found such as cannot lock all
 *                 nested objects.
 *
 * Note: This function find all direct and indirect references from the
 *              given object upto the given prune level in the nested graph.
 *              The given object is also included as a reference. Thus, the
 *              function can be seen as listing a graph of referenced/nested
 *              objects.
 *
 *        For performance reasons, the search for duplicate oids now uses an
 *        mht (hash table).  This means that we have to copy the oids into a
 *        non-relocatable place (see lc_ht_permoids below) until the entire
 *        graph is known.
 */
static LC_LOCKSET *
locator_all_reference_lockset (THREAD_ENTRY * thread_p, OID * oid, int prune_level, LOCK inst_lock, LOCK class_lock,
			       bool quit_on_errors)
{
  OID class_oid;		/* The class_oid of an inst */
  int max_refs, ref_num;	/* Max and reference number in request area */
  int max_stack;		/* Total size of stack */
  int stack_actual_size;	/* Actual size of stack */
  int level;			/* The current listing level */
  int oid_list_size = 0;	/* Oid list size */
  OID *oid_list = NULL;		/* List of ref for one object */
  LC_LOCKSET *lockset = NULL;	/* Building request for obj. */
  struct lc_lockset_reqobj *reqobjs;	/* Description of one inst */
  struct lc_lockset_reqobj *to_reqobjs;	/* Description of one inst */
  struct lc_lockset_classof *reqclasses;	/* Description of one class */
  int *stack = NULL;		/* The stack for the search */
  HEAP_SCANCACHE scan_cache;	/* Scan cache used for fetching purposes */
  SCAN_CODE scan;		/* Scan return value for an object */
  RECDES peek_recdes = RECDES_INITIALIZER;
  void *new_ptr;
  int i, tmp_ref_num, number;
  MHT_TABLE *lc_ht_permoids = NULL;	/* Hash table of already found oids */
  HL_HEAPID heap_id = HL_NULL_HEAPID;	/* Id of Heap allocator */
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  DISK_ISVALID valid;

  struct ht_obj_info
  {
    OID oid;
    int ref_num;
  };				/* info stored into hash table */
  struct ht_obj_info *ht_obj;

  /* Make sure that the object exists ? The client holds the OID with no lock. */
  valid = locator_check_client_oid (thread_p, oid, NULL);
  if (valid == DISK_ERROR)
    {
      ASSERT_ERROR ();
      goto error;
    }
  if (valid == DISK_INVALID)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, OID_AS_ARGS (oid));
      goto error;
    }
  if (!heap_does_exist (thread_p, NULL, oid))
    {
      if (er_errid () != ER_INTERRUPTED)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, oid->volid, oid->pageid, oid->slotid);
	}

      goto error;
    }

  /* Let's assume a number of references for allocation start purposes */
  max_refs = max_stack = LOCATOR_GUESS_NUM_NESTED_REFERENCES;

  lockset = locator_allocate_lockset (max_refs, inst_lock, class_lock, quit_on_errors);
  if (lockset == NULL)
    {
      goto error;
    }

  stack = (int *) db_private_alloc (thread_p, sizeof (*stack) * max_stack);
  if (stack == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*stack) * max_stack);
      goto error;
    }

  /* Use a hash table to speed up lockset verification when looking for cycles in the graph */
  lc_ht_permoids = mht_create_private ("Memory hash lc_allrefs", LOCATOR_GUESS_HT_SIZE, oid_hash, oid_compare_equals);
  if (lc_ht_permoids == NULL)
    {
      goto error;
    }

  /* Use a chunky memory manager, for fewer mallocs of small stuff */
  heap_id = db_create_ostk_heap (sizeof (struct ht_obj_info) * LOCATOR_GUESS_HT_SIZE);
  if (heap_id == HL_NULL_HEAPID)
    {
      goto error;
    }

  /* Initialize the stack */
  stack_actual_size = 0;
  level = 0;

  reqobjs = lockset->objects;
  reqclasses = lockset->classes;

  /*
   * Add first object to the stack and request structure.
   * Indicate that the object is only on the stack. That is, the object has
   * not been visited.
   * The cache coherence number is used to hold the level of the object in
   * the nested graph/tree
   */

  COPY_OID (&reqobjs->oid, oid);
  reqobjs->class_index = -1;
  reqobjs->chn = level;
  stack[stack_actual_size++] = lockset->num_reqobjs++;	/* Push */
  reqobjs++;

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      goto error;
    }

  /*
   * Start a kind of depth-first search algorithm to find out all references
   * until the prune level is reached
   */

  /* Start a scan cursor for getting several classes */
  if (heap_scancache_start (thread_p, &scan_cache, NULL, NULL, true, mvcc_snapshot) != NO_ERROR)
    {
      goto error;
    }

  while (stack_actual_size > 0)
    {
      ref_num = stack[--stack_actual_size];	/* Pop */

      /* Get the object to find out its direct references */
      OID_SET_NULL (&class_oid);
      scan =
	heap_get_visible_version (thread_p, &lockset->objects[ref_num].oid, &class_oid, &peek_recdes, &scan_cache,
				  PEEK, NULL_CHN, HEAP_RECDES_CONSUME_RAW_BYTES);
      if (scan != S_SUCCESS)
	{
	  if (scan != S_DOESNT_EXIST && (quit_on_errors == true || er_errid () == ER_INTERRUPTED))
	    {
	      (void) heap_scancache_end (thread_p, &scan_cache);
	      goto error;
	    }

	  /* Remove the object from the list of requested objects */
	  if (ref_num == lockset->num_reqobjs - 1)
	    {
	      /* Last element remove it */
	      lockset->num_reqobjs--;
	      reqobjs--;
	    }
	  else
	    {
	      /* Marked it as invalid */
	      OID_SET_NULL (&lockset->objects[ref_num].oid);
	    }
	  er_clear ();
	  continue;
	}

      /*
       * has the object been visited ?
       */
      if (lockset->objects[ref_num].class_index == -1)
	{
	  /*
	   * Object has never been visited. First time in the stack.
	   * Find its class and marked as listed in the lockset structure
	   */

	  /* Is this class already stored ? */

	  for (i = 0; i < lockset->num_classes_of_reqobjs; i++)
	    {
	      if (OID_EQ (&class_oid, &lockset->classes[i].oid))
		{
		  break;
		}
	    }
	  if (i < lockset->num_classes_of_reqobjs)
	    {
	      /* Class is already in the lockset class list array */
	      lockset->objects[ref_num].class_index = i;
	    }
	  else
	    {
	      /*
	       * Class is not in the lockset class list array.
	       * Make sure that this is a valid class
	       */
	      if (!heap_does_exist (thread_p, oid_Root_class_oid, &class_oid))
		{
		  /* Remove the object from the list of requested objects */
		  if (ref_num == lockset->num_reqobjs - 1)
		    {
		      /* Last element remove it */
		      lockset->num_reqobjs--;
		      reqobjs--;
		    }
		  else
		    {
		      /* Marked it as invalid */
		      OID_SET_NULL (&lockset->objects[ref_num].oid);
		    }
		  continue;
		}
	      COPY_OID (&reqclasses->oid, &class_oid);
	      reqclasses->chn = NULL_CHN;	/* Note that this is a level */
	      lockset->objects[ref_num].class_index = lockset->num_classes_of_reqobjs;
	      lockset->num_classes_of_reqobjs++;
	      reqclasses++;
	    }
	}

      /* Level for the directly referenced objects */

      level = lockset->objects[ref_num].chn + 1;
      if (prune_level >= 0 && level > prune_level)
	{
	  continue;
	}

      /*
       * Find all direct references from the given object
       */
      if (OID_IS_ROOTOID (&class_oid))
	{
	  continue;
	}
      number =
	heap_get_referenced_by (thread_p, &class_oid, &lockset->objects[ref_num].oid, &peek_recdes, &oid_list_size,
				&oid_list);
      if (number < 0 && quit_on_errors && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  /* a large list can be refused at shared_memory_limit: without it the client would miss objects unseen */
	  (void) heap_scancache_end (thread_p, &scan_cache);
	  goto error;
	}
      if (number <= 0)
	{
	  continue;
	}

      /*
       * Add the above references to the stack if these objects have not
       * been alredy visited or if their current level is smaller than their
       * visited level
       */

      if (oid_list == NULL || number <= 0)
	{
	  continue;
	}
      for (i = 0; i < number; i++)
	{
	  if (OID_ISNULL (&oid_list[i]))
	    {
	      continue;
	    }

	  ht_obj = (struct ht_obj_info *) mht_get (lc_ht_permoids, &oid_list[i]);
	  if (ht_obj != NULL)
	    {
	      tmp_ref_num = ht_obj->ref_num;
	      if (lockset->objects[tmp_ref_num].chn > level)
		{
		  /*
		   * Re-visit the object again since some of its
		   * references may have been pruned
		   */
		  lockset->objects[tmp_ref_num].chn = level;
		  /* push */
		  stack[stack_actual_size++] = tmp_ref_num;
		}
	    }
	  else
	    {
	      tmp_ref_num = lockset->num_reqobjs;
	      /*
	       * Push the object onto the stack.
	       * Make sure that we have area in the stack and the
	       * request area
	       */
	      if (stack_actual_size >= max_stack)
		{
		  /* Expand the stack */
		  if (number > LOCATOR_GUESS_NUM_NESTED_REFERENCES)
		    {
		      max_stack += number;
		    }
		  else
		    {
		      max_stack += LOCATOR_GUESS_NUM_NESTED_REFERENCES;
		    }
		  new_ptr = db_private_realloc (thread_p, stack, sizeof (*stack) * max_stack);
		  if (new_ptr == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      sizeof (*stack) * max_stack);
		      if (quit_on_errors == false)
			{
			  break;
			}
		      (void) heap_scancache_end (thread_p, &scan_cache);
		      goto error;
		    }
		  stack = (int *) new_ptr;
		}

	      if ((lockset->num_reqobjs + 1) > max_refs)
		{
		  if (number > LOCATOR_GUESS_NUM_NESTED_REFERENCES)
		    {
		      max_refs += number;
		    }
		  else
		    {
		      max_refs += LOCATOR_GUESS_NUM_NESTED_REFERENCES;
		    }
		  new_ptr = locator_reallocate_lockset (lockset, max_refs);
		  if (new_ptr == NULL)
		    {
		      if (quit_on_errors == false)
			{
			  break;
			}
		      (void) heap_scancache_end (thread_p, &scan_cache);
		      goto error;
		    }
		  lockset = (LC_LOCKSET *) new_ptr;
		  /* Find the new locations since the structure was reallocated */
		  reqobjs = lockset->objects + lockset->num_reqobjs;
		  reqclasses = lockset->classes + lockset->num_classes_of_reqobjs;
		}

	      /* Put object in the hash table */
	      ht_obj = (struct ht_obj_info *) db_ostk_alloc (heap_id, sizeof (*ht_obj));
	      if (ht_obj == NULL)
		{
		  if (quit_on_errors == false)
		    {
		      break;
		    }
		  (void) heap_scancache_end (thread_p, &scan_cache);
		  goto error;
		}
	      COPY_OID (&ht_obj->oid, &oid_list[i]);
	      ht_obj->ref_num = tmp_ref_num;

	      if (mht_put (lc_ht_permoids, &ht_obj->oid, ht_obj) != ht_obj)
		{
		  if (quit_on_errors == false)
		    {
		      break;
		    }
		  (void) heap_scancache_end (thread_p, &scan_cache);
		  goto error;
		}

	      /*
	       * Push the object
	       * Indicate that the object is only on the stack. That is,
	       * the object has not been visited.
	       * The cache coherence number is used to hold the level of
	       * the object in the nested graph/tree
	       */
	      COPY_OID (&reqobjs->oid, &oid_list[i]);
	      reqobjs->class_index = -1;
	      reqobjs->chn = level;
	      /* Push */
	      stack[stack_actual_size++] = lockset->num_reqobjs++;
	      reqobjs++;
	    }
	}
    }

  /* Cleanup */
  if (oid_list != NULL)
    {
      shmem_free_and_init (oid_list);
    }
  db_private_free_and_init (thread_p, stack);
  (void) heap_scancache_end (thread_p, &scan_cache);
  db_destroy_ostk_heap (heap_id);
  mht_destroy (lc_ht_permoids);

  /*
   * Set the cache coherence numbers as unknown (these are the ones of the
   * client workspace) and compact the array of requested objects. Note that
   * before we have used the chn as the level, so it needs to be reset.
   */

  number = 0;
  to_reqobjs = reqobjs = lockset->objects;
  for (i = 0; i < lockset->num_reqobjs; i++)
    {
      if (!OID_ISNULL (&reqobjs->oid))
	{
	  /* Move it to */
	  if (to_reqobjs != reqobjs)
	    {
	      memcpy (to_reqobjs, reqobjs, sizeof (*reqobjs));
	    }
	  to_reqobjs->chn = NULL_CHN;
	  to_reqobjs++;
	}
      else
	{
	  number++;
	}
      reqobjs++;
    }
  lockset->num_reqobjs -= number;

  for (i = 0; i < lockset->num_classes_of_reqobjs; i++)
    {
      lockset->classes[i].chn = CHN_UNKNOWN_ATCLIENT;
    }

  return lockset;

error:
  if (oid_list != NULL)
    {
      shmem_free_and_init (oid_list);
    }
  if (lc_ht_permoids != NULL)
    {
      mht_destroy (lc_ht_permoids);
      lc_ht_permoids = NULL;
    }
  if (stack != NULL)
    {
      db_private_free_and_init (thread_p, stack);
    }
  if (lockset != NULL)
    {
      locator_free_lockset (lockset);
      lockset = NULL;
    }
  if (heap_id != HL_NULL_HEAPID)
    {
      db_destroy_ostk_heap (heap_id);
    }

  return NULL;
}

/*
 * xlocator_fetch_all_reference_lockset () - Lock and fetch the requested objects and its
 *                                direct and indirect references
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   oid(in): The desired object in the root of nested references
 *   chn(in): Cache coherence number of desired object
 *   class_oid(in): Class identifier of the desired object
 *   class_chn(in): Cache coherence number of the class of the desired object
 *   lock(in): Lock to acquire on the desired object and its references
 *   quit_on_errors(in): Wheater to continue in case an error, such as an
 *                 object can be locked
 *   prune_level(in): Get references upto this level. If the value is <= 0
 *                 means upto an infonite level (i.e., all references).
 *   lockset(in/out): Request for finding the all references. This is set to
 *                 NULL when the references are unknown.
 *   fetch_area(in/out): Pointer to area where the objects are placed (Set as a
 *                 side effect)
 *
 */
int
xlocator_fetch_all_reference_lockset (THREAD_ENTRY * thread_p, OID * oid, int chn, OID * class_oid, int class_chn,
				      LOCK lock, int quit_on_errors, int prune_level, LC_LOCKSET ** lockset,
				      LC_COPYAREA ** fetch_area)
{
  int i;
  LOCK instance_lock;

  /* Find all the references */
  if (lock <= S_LOCK)
    {
      instance_lock = IS_LOCK;
    }
  else
    {
      instance_lock = IX_LOCK;
    }
  *lockset = locator_all_reference_lockset (thread_p, oid, prune_level, lock, instance_lock, quit_on_errors != 0);
  if (*lockset == NULL)
    {
      return ER_FAILED;
    }

  /*
   * Set the known cache coherence numbers of the desired object and its
   * class
   */

  if (chn != NULL_CHN)
    {
      for (i = 0; i < (*lockset)->num_reqobjs; i++)
	{
	  if (OID_EQ (oid, &(*lockset)->objects[i].oid))
	    {
	      (*lockset)->objects[i].chn = chn;
	      break;
	    }
	}
    }

  if (class_oid != NULL && class_chn != NULL_CHN)
    {
      for (i = 0; i < (*lockset)->num_classes_of_reqobjs; i++)
	{
	  if (OID_EQ (class_oid, &(*lockset)->classes[i].oid))
	    {
	      (*lockset)->classes[i].chn = class_chn;
	      break;
	    }
	}
    }

  /* Get the first batch of classes and objects */
  return xlocator_fetch_lockset (thread_p, *lockset, fetch_area);
}

/*
 * xlocator_does_exist () - Does object exist? if it does prefetch it
 *
 * return: Either of (LC_EXIST, LC_DOESNOT_EXIST, LC_ERROR)
 *
 *   oid(in): Object identifier of desired object
 *   chn(in): Cache coherence number of object
 *   lock(in): Lock to acquire for the object
 *   fetch_type(in): fetch type
 *   class_oid(in): Class identifier of the object
 *   class_chn(in): Cache coherence number of the class of the object
 *   need_fetching(in):
 *   prefetching(in): true if prefetching of some of the object neighbors is
 *                 desired.
 *   fetch_area(in/out):  Pointer to area where the objects are placed
                   (set to point to fetching area)
 *
 * Note:This function checks if the desired object exist. An error is
 *              not set if the object does not exist. If the object exists and
 *              prefetching is desired, prefetching is done for the object and
 *              some of its neighbors.
 */
int
xlocator_does_exist (THREAD_ENTRY * thread_p, OID * oid, int chn, LOCK lock, LC_FETCH_VERSION_TYPE fetch_version_type,
		     OID * class_oid, int class_chn, int need_fetching, int prefetching, LC_COPYAREA ** fetch_area)
{
  OID tmp_oid;
  SCAN_CODE scan_code = S_SUCCESS;

  if (need_fetching && fetch_area != NULL)
    {
      *fetch_area = NULL;
    }

  if (class_oid == NULL)
    {
      class_oid = &tmp_oid;
      OID_SET_NULL (class_oid);
    }

  /* the client holds the OID with no lock: its heap may be destroyed and the page given to another file */
  switch (locator_check_client_oid (thread_p, oid, class_oid))
    {
    case DISK_VALID:
      break;
    case DISK_INVALID:
      return LC_DOESNOT_EXIST;
    default:
      ASSERT_ERROR ();
      return LC_ERROR;
    }

  /* Prefetch the object if that operation is desirable */
  if (need_fetching && fetch_area != NULL)
    {
      int ret = locator_fetch_object (thread_p, oid, NULL_CHN, lock, fetch_version_type, fetch_version_type,
				      class_oid, class_chn, prefetching, fetch_area);
      if (ret == ER_FAILED)
	{
	  ASSERT_ERROR ();
	  if (lock != NULL_LOCK)
	    {
	      lock_unlock_object (thread_p, oid, class_oid, lock, false);
	    }
	  return LC_ERROR;
	}
      else if (ret != NO_ERROR)
	{
	  return LC_DOESNOT_EXIST;
	}

      /* success -> fall through */
    }
  else
    {
      if (lock != NULL_LOCK)
	{
	  /* try to aquire requested lock or the appropriate one; it will be decided according to class type */
	  SCAN_OPERATION_TYPE op_type;
	  HEAP_SCANCACHE scan_cache;

	  op_type = locator_decide_operation_type (lock, fetch_version_type);

	  (void) heap_scancache_quick_start (&scan_cache);

	  scan_code = locator_get_object (thread_p, oid, class_oid, NULL, &scan_cache, op_type, lock, PEEK, NULL_CHN,
					  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  heap_scancache_end (thread_p, &scan_cache);
	  if (scan_code == S_ERROR)
	    {
	      ASSERT_ERROR ();
	      return LC_ERROR;
	    }
	  else if (scan_code != S_SUCCESS)
	    {
	      return LC_DOESNOT_EXIST;
	    }
	}
      else if (!heap_does_exist (thread_p, class_oid, oid))
	{
	  /* object doesn't exist */
	  return LC_DOESNOT_EXIST;
	}

      /* success -> fall through */
    }

  /* Success */
  return LC_EXIST;
}

/*
 * locator_start_force_scan_cache () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   scan_cache(in/out):
 *   hfid(in):
 *   class_oid(in):
 *   op_type(in):
 */
int
locator_start_force_scan_cache (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const HFID * hfid,
				const OID * class_oid, int op_type)
{
  return heap_scancache_start_modify (thread_p, scan_cache, hfid, class_oid, op_type, NULL);
}

/*
 * locator_end_force_scan_cache () -
 *
 * return:
 *
 *   scan_cache(in):
 */
void
locator_end_force_scan_cache (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache)
{
  heap_scancache_end_modify (thread_p, scan_cache);
}

/*
 * locator_index_has_attr () - is any of the attributes a column of the index?
 *
 * return: true when one is, or when att_id stands for every attribute (NULL or empty)
 */
static bool
locator_index_has_attr (OR_INDEX * index, ATTR_ID * att_id, int n_att_id)
{
  int i, j;

  if (att_id == NULL || n_att_id <= 0)
    {
      return true;
    }
  for (i = 0; i < index->n_atts; i++)
    {
      for (j = 0; j < n_att_id; j++)
	{
	  if (att_id[j] == (ATTR_ID) index->atts[i]->id)
	    {
	      return true;
	    }
	}
    }
  return false;
}

/*
 * locator_update_may_change_index () - may an UPDATE of the attributes change an index of the class?
 *
 * return: true when an index has one of them, or has a filter predicate, which may read any attribute
 */
static bool
locator_update_may_change_index (OR_CLASSREP * classrep, ATTR_ID * att_id, int n_att_id)
{
  int i;

  for (i = 0; i < classrep->n_indexes; i++)
    {
      if (classrep->indexes[i].filter_predicate != NULL
	  || locator_index_has_attr (&classrep->indexes[i], att_id, n_att_id))
	{
	  return true;
	}
    }
  return false;
}

/*
 * locator_check_foreign_key () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in):
 *   class_oid(in):
 *   inst_oid(in):
 *   recdes(in):
 *   new_recdes(in):
 *   is_cached(in):
 *   copyarea(in):
 *   att_id(in): the attributes an UPDATE assigns; NULL for every attribute
 *   n_att_id(in): their number
 */
static int
locator_check_foreign_key (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid, OID * inst_oid, RECDES * recdes,
			   RECDES * new_recdes, bool * is_cached, LC_COPYAREA ** copyarea, ATTR_ID * att_id,
			   int n_att_id)
{
  int num_found, i;
  HEAP_CACHE_ATTRINFO index_attrinfo;
  HEAP_IDX_ELEMENTS_INFO idx_info;
  BTID btid, local_btid;
  DB_VALUE *key_dbvalue;
  DB_VALUE dbvalue;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf;
  OR_INDEX *index;
  OID unique_oid;
  OID part_oid;
  HFID class_hfid;
  bool has_null;
  int error_code = NO_ERROR;
  PRUNING_CONTEXT pcontext;
  bool clear_pcontext = false;
  OR_CLASSREP *classrepr = NULL;
  int classrepr_cacheindex = -1;
  BTREE_SEARCH ret;
  bool values_read = false;
  bool has_fk = false, is_key_assigned = false;
  OID pk_root_oid;

  db_make_null (&dbvalue);
  OID_SET_NULL (&pk_root_oid);

  aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);

  /* Look before the attribute information of the indexes is made for this row: most classes have no foreign key, and an
   * UPDATE that assigns neither a foreign key nor the primary key has nothing to check (see the loop below) */
  classrepr = heap_classrepr_get (thread_p, class_oid, NULL, NULL_REPRID, &classrepr_cacheindex);
  if (classrepr == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  for (i = 0; i < classrepr->n_indexes; i++)
    {
      index = &classrepr->indexes[i];
      if (index->type == BTREE_FOREIGN_KEY || index->type == BTREE_PRIMARY_KEY)
	{
	  has_fk = has_fk || index->type == BTREE_FOREIGN_KEY;
	  is_key_assigned = is_key_assigned || locator_index_has_attr (index, att_id, n_att_id);
	}
    }
  heap_classrepr_free_and_init (classrepr, &classrepr_cacheindex);
  if (!has_fk || !is_key_assigned)
    {
      return NO_ERROR;
    }

  num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &index_attrinfo, &idx_info);
  if (num_found <= 0)
    {
      /* a foreign key has a column to read, so this is a failure: the row cannot pass unchecked */
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  /* when the UPDATE SETs the primary key, pk_root_oid is the class a foreign key names for it (a partition's root) */
  for (i = 0; att_id != NULL && n_att_id > 0 && i < idx_info.num_btids; i++)
    {
      index = &(index_attrinfo.last_classrepr->indexes[i]);
      if (index->type == BTREE_PRIMARY_KEY && locator_index_has_attr (index, att_id, n_att_id))
	{
	  COPY_OID (&pk_root_oid, class_oid);
	  if (index_attrinfo.last_classrepr->has_partition_info > 0)
	    {
	      error_code = partition_find_root_class_oid (thread_p, class_oid, &pk_root_oid);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }
	  break;
	}
    }

  for (i = 0; i < idx_info.num_btids; i++)
    {
      index = &(index_attrinfo.last_classrepr->indexes[i]);
      if (index->type != BTREE_FOREIGN_KEY)
	{
	  continue;
	}
      if (!locator_index_has_attr (index, att_id, n_att_id)
	  && (OID_ISNULL (&pk_root_oid)
	      || (!OID_EQ (&index->fk->ref_class_oid, class_oid) && !OID_EQ (&index->fk->ref_class_oid, &pk_root_oid))))
	{
	  /* the row keeps its entry, which a parent DELETE meets; checking would only wait on that DELETE. Not so when
	   * the row's own key changes and the foreign key refers to it: the row may be its own parent */
	  continue;
	}

      if (idx_info.has_single_col && !values_read)
	{
	  error_code = heap_attrinfo_read_dbvalues (thread_p, inst_oid, recdes, &index_attrinfo);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	  values_read = true;
	}

      /* must be updated when key_prefix_length will be added for FK and PK */
      key_dbvalue =
	heap_attrvalue_get_key (thread_p, i, &index_attrinfo, recdes, &btid, &dbvalue, aligned_buf, NULL, NULL);
      if (key_dbvalue == NULL)
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      /* SQL standard defines as follows:
       * If no <match type> was specified then, for each row R1 of the referencing table,
       * either at least one of the values of the referencing columns in R1 shall be a null value,
       * or the value of each referencing column in R1 shall be equal to the value of
       * the corresponding referenced column in some row of the referenced table.
       * Please notice that we don't currently support <match type>.
       */
      if (index->n_atts > 1)
	{
	  assert (DB_VALUE_TYPE (key_dbvalue) == DB_TYPE_MIDXKEY || DB_VALUE_TYPE (key_dbvalue) == DB_TYPE_NULL);
	  has_null = btree_multicol_key_has_null (key_dbvalue);
	}
      else
	{
	  has_null = DB_IS_NULL (key_dbvalue);
	}

      if (!has_null)
	{
	  /* get class representation to find partition information */
	  classrepr =
	    heap_classrepr_get (thread_p, &index->fk->ref_class_oid, NULL, NULL_REPRID, &classrepr_cacheindex);
	  if (classrepr == NULL)
	    {
	      error_code = ER_FAILED;
	      goto error;
	    }
	  if (classrepr->has_partition_info > 0)
	    {
	      (void) partition_init_pruning_context (&pcontext);
	      clear_pcontext = true;
	      error_code =
		partition_load_pruning_context (thread_p, &index->fk->ref_class_oid, DB_PARTITIONED_CLASS, &pcontext);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }

	  BTID_COPY (&local_btid, &index->fk->ref_class_pk_btid);
	  COPY_OID (&part_oid, &index->fk->ref_class_oid);

	  if (classrepr->has_partition_info > 0 && pcontext.partitions != NULL)
	    {
	      error_code = partition_prune_unique_btid (&pcontext, key_dbvalue, &part_oid, &class_hfid, &local_btid);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }

	  /* the class representation and the pruning context only lead to the index to search: release them for this
	   * key, or each key but the last leaves the cache entry of its referenced class fixed */
	  if (clear_pcontext == true)
	    {
	      partition_clear_pruning_context (&pcontext);
	      clear_pcontext = false;
	    }
	  heap_classrepr_free_and_init (classrepr, &classrepr_cacheindex);

	  /* a NULL btid: no partition can hold the key */
	  ret = BTID_IS_NULL (&local_btid) ? BTREE_KEY_NOTFOUND
	    : xbtree_find_unique_fk_existence (thread_p, &local_btid, key_dbvalue, &part_oid, &unique_oid, true);
	  if (ret == BTREE_KEY_NOTFOUND)
	    {
	      char *val_print = NULL;
	      TP_DOMAIN *key_type = NULL;

	      /* the search gave a multi-column key the domain of the parent index, whose NUMERIC precision and
	       * scale can differ, so print it in the domain of its own index */
	      if (DB_VALUE_TYPE (key_dbvalue) == DB_TYPE_MIDXKEY
		  && xbtree_get_key_type (thread_p, btid, &key_type) == NO_ERROR)
		{
		  key_dbvalue->data.midxkey.domain = key_type;
		}

	      val_print = pr_valstring (key_dbvalue);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_INVALID, 2, index->fk->fkname,
		      (val_print ? val_print : "unknown value"));
	      error_code = ER_FK_INVALID;
	      if (val_print)
		{
		  db_private_free (thread_p, val_print);
		}

	      if (key_dbvalue == &dbvalue)
		{
		  pr_clear_value (&dbvalue);
		}

	      if (LOG_CHECK_LOG_APPLIER (thread_p))
		{
		  continue;
		}

	      goto error;
	    }
	  else if (ret == BTREE_ERROR_OCCURRED)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      goto error;
	    }
	  assert (ret == BTREE_KEY_FOUND);
	}

      if (key_dbvalue == &dbvalue)
	{
	  pr_clear_value (&dbvalue);
	}
    }

error:
  /* the key of a multi-column foreign key can own a buffer (heap_attrvalue_get_key) when an error leaves the loop */
  pr_clear_value (&dbvalue);
  if (clear_pcontext == true)
    {
      partition_clear_pruning_context (&pcontext);
    }
  if (classrepr != NULL)
    {
      heap_classrepr_free_and_init (classrepr, &classrepr_cacheindex);
    }
  heap_attrinfo_end (thread_p, &index_attrinfo);
  return error_code;
}

/*
 * locator_note_accepted () - note the active inserter, if any, of an entry a phase 1 scan accepts
 *
 * Note: snapshot must be the snapshot member of a LOCATOR_RESTRICT_SNAPSHOT. The scan saves the entry's OID right
 *	 after this at position *n_saved, so the inserter goes to the same position; an entry accepted but not saved
 *	 is overwritten by the next one.
 */
static void
locator_note_accepted (THREAD_ENTRY * thread_p, MVCC_SNAPSHOT * snapshot, MVCC_REC_HEADER * rec_header)
{
  LOCATOR_RESTRICT_SNAPSHOT *rs = (LOCATOR_RESTRICT_SNAPSHOT *) snapshot;
  int at = *rs->n_saved;

  if (at < rs->inserters_cap)
    {
      rs->inserters[at] = (MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (rec_header)
			   && logtb_is_active_other_mvccid (thread_p, MVCC_GET_INSID (rec_header)))
	? MVCC_GET_INSID (rec_header) : MVCCID_NULL;
    }
}

/*
 * locator_is_other_row () - whether the last version at an OID phase 1 found being inserted is another row
 *
 * Note: undoing an insert frees its slot at once, and a later insert can take it. An update of the gathered row
 *	 keeps a previous version; an insert id all can see is older than this statement's snapshot.
 */
static bool
locator_is_other_row (const MVCC_REC_HEADER * header, MVCCID inserter)
{
  return (inserter != MVCCID_NULL && MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (header)
	  && MVCC_GET_INSID (header) != inserter && !MVCC_IS_HEADER_PREV_VERSION_VALID (header));
}

/*
 * locator_satisfies_child_of_locked_parent () - snapshot function for the children of a parent row this
 *						 transaction holds locked
 *
 * return: SNAPSHOT_SATISFIED for a child to act on
 *
 * Children are taken as they are now, not by the statement snapshot. An entry whose inserter is still active counts:
 * the foreign key check takes no parent row lock and may have passed, so that inserter is waited out before the child
 * is locked (locator_wait_out_child_writer ()). Rows loaded without the check (loaddb) are not covered.
 */
static MVCC_SATISFIES_SNAPSHOT_RESULT
locator_satisfies_child_of_locked_parent (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * rec_header,
					  MVCC_SNAPSHOT * snapshot)
{
  switch (mvcc_satisfies_delete (thread_p, rec_header))
    {
    case DELETE_RECORD_CAN_DELETE:
    case DELETE_RECORD_DELETE_IN_PROGRESS:
    case DELETE_RECORD_INSERT_IN_PROGRESS:
      locator_note_accepted (thread_p, snapshot, rec_header);
      return SNAPSHOT_SATISFIED;
    default:
      return TOO_OLD_FOR_SNAPSHOT;
    }
}

/*
 * locator_peek_last_header () - Read, without a lock, the MVCC header of the object's last version
 *
 * return: scan code of the read; header is set only on S_SUCCESS
 *   context(in/out): heap get context; given back unfixed, so that the caller may block next
 */
static SCAN_CODE
locator_peek_last_header (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, MVCC_REC_HEADER * header)
{
  SCAN_CODE scan;

  /* read the slot as a heap scan does: a slot an undone insert freed may hold another row's REC_NEWHOME by now, and
   * that, like an empty slot, is S_DOESNT_EXIST rather than an error */
  scan = heap_prepare_get_context (thread_p, context, true, LOG_WARNING_IF_DELETED);
  if (scan == S_SUCCESS)
    {
      scan = heap_get_mvcc_header (thread_p, context, header);
    }

  if (context->scan_cache != NULL && context->scan_cache->cache_last_fix_page
      && context->home_page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &context->home_page_watcher);
    }
  heap_clean_get_context (thread_p, context);
  return scan;
}

/*
 * locator_header_writer () - the other transaction that wrote the version of this header and has not ended: a
 *			      deleter stamps the delete id, an inserter or an updater the insert id
 *
 * return: its MVCCID, or MVCCID_NULL
 */
static MVCCID
locator_header_writer (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * header)
{
  if (MVCC_IS_HEADER_DELID_VALID (header) && logtb_is_active_other_mvccid (thread_p, MVCC_GET_DELID (header)))
    {
      return MVCC_GET_DELID (header);
    }
  if (MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (header) && logtb_is_active_other_mvccid (thread_p, MVCC_GET_INSID (header)))
    {
      return MVCC_GET_INSID (header);
    }
  return MVCCID_NULL;
}

/*
 * locator_wait_out_child_writer () - wait, without the child's row lock, for another transaction that wrote the
 *				       child's last version (inserted, updated or deleted it) and is still active
 *
 * return: NO_ERROR or error code
 *
 *   mode(in): the lock the statement asks for on the child, for the diagnostics of the wait
 *   inserter(in): the active inserter phase 1 found writing the child, or MVCCID_NULL
 *
 * Note: a writer is found by its stamp, not by a row lock: an inserter takes none, and an updater gives its own
 *	 back at the end of a successful statement unless an enclosing statement or its class keeps it. Locking the
 *	 child first and waiting in the locked read would hold the lock against such a writer, and one that reaches
 *	 the row again where no owner check lets it pass (a unique-key check of the same key, say) would wait for us:
 *	 a deadlock. A transaction that holds the child's X with no stamp (SELECT ... FOR UPDATE, an updater before
 *	 its heap write) is not seen here; phase 3 meets it and waits with no child of the key held
 *	 (locator_try_lock_gathered_child ()).
 */
static int
locator_wait_out_child_writer (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, LOCK mode, MVCCID inserter)
{
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER header;
  LK_STAMP_SEEN writer = { MVCCID_NULL, 0, {*oid, *class_oid, mode} };
  SCAN_CODE scan;
  int error_code;

  while (true)
    {
      /* read before the header: see lock_get_tran_wake_generation () */
      writer.wake_gen = lock_get_tran_wake_generation ();
      heap_init_get_context (thread_p, &context, oid, class_oid, NULL, NULL, PEEK, NULL_CHN,
			     HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
      context.latch_mode = PGBUF_LATCH_READ;
      scan = locator_peek_last_header (thread_p, &context, &header);
      if (scan == S_ERROR && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}
      if (scan == S_SUCCESS && locator_is_other_row (&header, inserter))
	{
	  /* the gathered insert was undone; this row's writer came after phase 1 and may wait on our mark */
	  return NO_ERROR;
	}
      writer.owner = (scan == S_SUCCESS) ? locator_header_writer (thread_p, &header) : MVCCID_NULL;
      if (writer.owner == MVCCID_NULL)
	{
	  /* nothing to wait for, or nothing left to read (a slot freed, or taken by another row's address or moved
	   * record): the locked read decides, and skips the child as it always has */
	  if (scan != S_SUCCESS)
	    {
	      er_clear ();
	    }
	  return NO_ERROR;
	}
      error_code = logtb_wait_for_tran_end (thread_p, &writer);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
}

/*
 * locator_satisfies_child_being_written () - snapshot function for the foreign-key entries another transaction
 *					       inserted or delete-marked and has not ended
 *
 * Note: an entry its inserter has delete-marked since (the child moved on, or deleted) counts by its insert id: that
 *	 writer took no parent row lock either.
 */
static MVCC_SATISFIES_SNAPSHOT_RESULT
locator_satisfies_child_being_written (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * rec_header, MVCC_SNAPSHOT * snapshot)
{
  if ((MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (rec_header)
       && logtb_is_active_other_mvccid (thread_p, MVCC_GET_INSID (rec_header)))
      || (MVCC_IS_HEADER_DELID_VALID (rec_header)
	  && logtb_is_active_other_mvccid (thread_p, MVCC_GET_DELID (rec_header))))
    {
      locator_note_accepted (thread_p, snapshot, rec_header);
      return SNAPSHOT_SATISFIED;
    }
  return TOO_OLD_FOR_SNAPSHOT;
}

/*
 * locator_child_still_refers () - whether a locked child, read at its latest version, still refers to parent_key
 *
 * return: NO_ERROR or error code
 *
 *   attr_info(in): the child class's foreign key columns
 *   parent_key(in): the key being deleted or updated; a midxkey carries the domain it was written with
 *   refers(out): true when the child's foreign key still equals parent_key
 *
 * The child was enumerated before its lock was granted; the writer the lock waited for may have moved it to another
 * parent.
 */
static int
locator_child_still_refers (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info, BTID * fk_btid, OID * oid,
			    RECDES * recdes, DB_VALUE * parent_key, bool * refers)
{
  OR_CLASSREP *rep = attr_info->last_classrepr;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT];
  DB_VALUE child_key_buf;
  DB_VALUE *child_key;
  TP_DOMAIN *key_domain = NULL;
  DB_VALUE_COMPARE_RESULT c;
  BTID btid;
  int index_pos;
  int error_code = NO_ERROR;

  for (index_pos = 0; index_pos < rep->n_indexes; index_pos++)
    {
      if (BTID_IS_EQUAL (&rep->indexes[index_pos].btid, fk_btid))
	{
	  break;
	}
    }
  assert (index_pos < rep->n_indexes);

  error_code = heap_attrinfo_read_dbvalues (thread_p, oid, recdes, attr_info);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  db_make_null (&child_key_buf);
  child_key = heap_attrvalue_get_key (thread_p, index_pos, attr_info, recdes, &btid, &child_key_buf,
				      PTR_ALIGN (buf, MAX_ALIGNMENT), NULL, &key_domain);
  if (child_key == NULL)
    {
      return ER_FAILED;
    }

  *refers = false;
  if (!DB_IS_NULL (child_key))
    {
      if (DB_VALUE_TYPE (child_key) == DB_TYPE_MIDXKEY)
	{
	  /* Read in the PK's domain, as the foreign key check reads it: the FK index orders every column ascending,
	   * and pr_midxkey_compare () refuses columns whose directions differ. */
	  key_domain = parent_key->data.midxkey.domain;
	  child_key->data.midxkey.domain = key_domain;
	}
      c = btree_compare_key (parent_key, child_key, key_domain, 1, 1, NULL);
      if (c == DB_UNK)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	}
      *refers = (c == DB_EQ);
    }

  if (child_key == &child_key_buf)
    {
      pr_clear_value (&child_key_buf);
    }
  (void) heap_attrinfo_clear_dbvalues (attr_info);
  return error_code;
}

/*
 * locator_lock_gathered_child () - X lock a gathered child and copy its latest version into recdes
 *
 * return: NO_ERROR or error code
 *
 *   gone(out): the child no longer exists
 */
static int
locator_lock_gathered_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
			     HEAP_SCANCACHE * scan_cache, bool * gone)
{
  SCAN_CODE scan_code;

  *gone = false;
  recdes->data = NULL;
  /* kept to commit; a child row we stamped ourselves is touched again without its lock */
  scan_code = locator_lock_and_get_object (thread_p, oid, class_oid, recdes, scan_cache, X_LOCK, COPY, NULL_CHN,
					   LOG_ERROR_IF_DELETED, false, true, HEAP_RECDES_DONT_CONSUME_RAW_BYTES, NULL);
  return locator_gathered_child_read_result (scan_code, oid, gone);
}

/*
 * locator_gathered_child_read_result () - what the read of a gathered child tells phase 3
 *
 * return: NO_ERROR when the child was read, or is gone (*gone set); otherwise the error of the read
 */
static int
locator_gathered_child_read_result (SCAN_CODE scan, const OID * oid, bool * gone)
{
  int error_code;

  if (scan == S_SUCCESS)
    {
      return NO_ERROR;
    }

  if (scan == S_DOESNT_EXIST)
    {
      /* deleted since it was gathered, by the writer its lock waited for or by a cascade of this statement */
      er_log_debug (ARG_FILE_LINE, "gathered child gone: oid ( %d|%d|%d )\n", oid->volid, oid->pageid, oid->slotid);
      *gone = true;
      return NO_ERROR;
    }

  error_code = er_errid ();
  return error_code == NO_ERROR ? ER_FAILED : error_code;
}

static void
locator_child_conflict_clear (LOCATOR_CHILD_CONFLICT * conflict)
{
  OID_SET_NULL (&conflict->oid);
  conflict->writer.owner = MVCCID_NULL;
  conflict->writer.wake_gen = 0;
}

static bool
locator_child_conflict_is_set (const LOCATOR_CHILD_CONFLICT * conflict)
{
  return !OID_ISNULL (&conflict->oid) || conflict->writer.owner != MVCCID_NULL;
}

/*
 * locator_read_taken_child () - the read of locator_lock_gathered_child () for a child whose X this call has just
 *				 taken, without its wait: a writer that has not ended is named in conflict instead
 *
 * return: NO_ERROR or error code
 *   gone(out): the child no longer exists
 */
static int
locator_read_taken_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
			  HEAP_SCANCACHE * scan_cache, bool * gone, LOCATOR_CHILD_CONFLICT * conflict)
{
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER header;
  SCAN_CODE scan;
  bool is_mvcc_class = !mvcc_is_mvcc_disabled_class (class_oid);
  int error_code;

  *gone = false;
  recdes->data = NULL;
  if (heap_scan_cache_allocate_area (thread_p, scan_cache, DB_PAGESIZE * 2) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  /* before the header: see lock_get_tran_wake_generation () */
  conflict->writer.wake_gen = lock_get_tran_wake_generation ();
  heap_init_get_context (thread_p, &context, oid, class_oid, recdes, scan_cache, COPY, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  scan = heap_get_last_version (thread_p, &context);
  if (scan == S_SUCCESS && is_mvcc_class)
    {
      if (or_mvcc_get_header (recdes, &header) != NO_ERROR)
	{
	  scan = S_ERROR;
	}
      else
	{
	  conflict->writer.owner = locator_header_writer (thread_p, &header);
	  COPY_OID (&conflict->writer.target.oid, oid);
	  COPY_OID (&conflict->writer.target.class_oid, class_oid);
	  conflict->writer.target.mode = X_LOCK;	/* phase 3 takes the child's X */
	  if (conflict->writer.owner == MVCCID_NULL)
	    {
	      (void) locator_has_isolation_conflict (thread_p, &context, &header, &scan);
	    }
	}
    }
  if (context.scan_cache != NULL && context.scan_cache->cache_last_fix_page && context.home_page_watcher.pgptr != NULL)
    {
      /* the caller may wait next (a conflict): leave no page fixed in scan_cache */
      pgbuf_ordered_unfix (thread_p, &context.home_page_watcher);
    }
  heap_clean_get_context (thread_p, &context);

  return locator_gathered_child_read_result (scan, oid, gone);
}

/*
 * locator_try_lock_gathered_child () - lock a gathered child and read it without waiting
 *
 * return: NO_ERROR or error code
 *
 *   gone(out): the child no longer exists
 *   conflict(out): set, with nothing kept locked by this call, when the lock is busy or the last version has a writer
 *		    that has not ended; otherwise the call leaves at most one request on the child's X
 *
 * Note: phase 3 holds the children it locked so far, so it must not wait: a holder without a stamp (SELECT ... FOR
 *	 UPDATE) or a writer that came after phase 2 may come back to one of them, a deadlock through child rows only.
 */
static int
locator_try_lock_gathered_child (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
				 HEAP_SCANCACHE * scan_cache, bool * gone, LOCATOR_CHILD_CONFLICT * conflict)
{
  HEAP_GET_CONTEXT context;
  bool ours = false;
  int error_code = NO_ERROR;

  *gone = false;

  /* on an X held before, the request is only counted again; the unlock restores the count, not the mode */
  if (lock_object (thread_p, oid, class_oid, X_LOCK, LK_COND_LOCK) == LK_GRANTED)
    {
      error_code = locator_read_taken_child (thread_p, oid, class_oid, recdes, scan_cache, gone, conflict);
      if (error_code != NO_ERROR || *gone || conflict->writer.owner != MVCCID_NULL)
	{
	  lock_unlock_object_donot_move_to_non2pl (thread_p, oid, class_oid, X_LOCK);
	  return error_code;
	}
      return NO_ERROR;
    }

  /* our own last version: other writers wait on our stamp, so the locked read queues ahead of them
   * (locator_lock_object_unless_ours ()) and waits at most for an S holder */
  heap_init_get_context (thread_p, &context, oid, class_oid, NULL, NULL, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  context.latch_mode = PGBUF_LATCH_READ;
  error_code = locator_last_version_is_ours (thread_p, &context, &ours);
  heap_clean_get_context (thread_p, &context);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  if (!ours)
    {
      COPY_OID (&conflict->oid, oid);
      return NO_ERROR;
    }

  /* no other writer can stamp over our version: the locked read has no writer to wait for */
  return locator_lock_gathered_child (thread_p, oid, class_oid, recdes, scan_cache, gone);
}

/*
 * locator_gathered_row_gone () - whether a row phase 1 found being inserted is gone: the slot is empty or taken by
 *				   another row
 *
 * return: NO_ERROR or error code
 */
static int
locator_gathered_row_gone (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, MVCCID inserter, bool * gone)
{
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER header;
  SCAN_CODE scan;
  int error_code;

  heap_init_get_context (thread_p, &context, oid, class_oid, NULL, NULL, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  context.latch_mode = PGBUF_LATCH_READ;
  scan = locator_peek_last_header (thread_p, &context, &header);
  if (scan == S_ERROR && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  if (scan != S_SUCCESS)
    {
      er_clear ();
      *gone = true;
      return NO_ERROR;
    }
  *gone = locator_is_other_row (&header, inserter);
  return NO_ERROR;
}

/*
 * locator_keep_referring_children () - lock and re-check one batch of gathered children
 *
 * return: NO_ERROR or error code
 *
 *   gathered(in): the list the batch was read from, for the inserters phase 1 found
 *   oids(in/out): the batch; the children that still refer to parent_key are moved to its front
 *   n_kept(out): how many were moved to the front
 *   conflict(out): set when a child could not be locked without waiting; the batch stops there
 *   may_wait(in): past LOCATOR_CHILD_RESTART_MAX: lock and wait holding; no conflict is set
 *
 * A child that no longer refers to parent_key is unlocked.
 */
static int
locator_keep_referring_children (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref, HEAP_CACHE_ATTRINFO * fk_attr_info,
				 DB_VALUE * parent_key, RECDES * recdes, HEAP_SCANCACHE * scan_cache,
				 const LOCATOR_KEPT_CHILDREN * gathered, OID * oids,
				 int n_oids, int *n_kept, LOCATOR_CHILD_CONFLICT * conflict, bool may_wait)
{
  int i, error_code;

  *n_kept = 0;
  for (i = 0; i < n_oids; i++)
    {
      MVCCID inserter = locator_gathered_inserter (gathered, &oids[i]);
      bool gone, refers = false;

      if (inserter != MVCCID_NULL)
	{
	  /* phase 2 waited for the inserter, so its insert stays as read here; locking first would wait for the
	   * writer of a row that took the slot */
	  error_code = locator_gathered_row_gone (thread_p, &oids[i], &fkref->self_oid, inserter, &gone);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	  if (gone)
	    {
	      continue;
	    }
	}
      if (may_wait)
	{
	  error_code = locator_lock_gathered_child (thread_p, &oids[i], &fkref->self_oid, recdes, scan_cache, &gone);
	}
      else
	{
	  error_code =
	    locator_try_lock_gathered_child (thread_p, &oids[i], &fkref->self_oid, recdes, scan_cache, &gone, conflict);
	}
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (locator_child_conflict_is_set (conflict))
	{
	  return NO_ERROR;
	}
      if (gone)
	{
	  continue;
	}

      error_code =
	locator_child_still_refers (thread_p, fk_attr_info, &fkref->self_btid, &oids[i], recdes, parent_key, &refers);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (!refers)
	{
	  lock_unlock_object_donot_move_to_non2pl (thread_p, &oids[i], &fkref->self_oid, X_LOCK);
	  continue;
	}
      oids[(*n_kept)++] = oids[i];
    }

  return NO_ERROR;
}

/*
 * locator_wait_out_child_conflict () - phase 3 met a busy child: give back the children it took, wait with no child
 *					 of the key locked, then rewind the key's list for phase 3
 *
 * return: NO_ERROR or error code
 *   kept(in/out): what phase 3 kept from the earlier batches of the key; cleared
 *   batch(in): holds the n_batch children kept from this batch; read into, too
 *   n_restart(in/out): at LOCATOR_CHILD_RESTART_MAX, phase 2 runs once more and phase 3 then waits holding
 *
 * Note: the parent is delete-marked, so no child can join the key. Before the cap phase 2 is not redone: phase 3
 *	 meets any writer it would wait for.
 */
static int
locator_wait_out_child_conflict (THREAD_ENTRY * thread_p, OR_INDEX * index, LOCATOR_KEPT_CHILDREN * collected,
				 int fk_i, OID * class_oid, LOCATOR_KEPT_CHILDREN * kept, BTREE_ISCAN_OID_LIST * batch,
				 int n_batch, LOCATOR_CHILD_CONFLICT * conflict, int *n_restart)
{
  int i, n, error_code;

  for (i = 0; i < n_batch; i++)
    {
      lock_unlock_object_donot_move_to_non2pl (thread_p, &batch->oidp[i], class_oid, X_LOCK);
    }
  do
    {
      error_code = locator_kept_read (thread_p, kept, batch->oidp, batch->capacity, &n);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      for (i = 0; i < n; i++)
	{
	  lock_unlock_object_donot_move_to_non2pl (thread_p, &batch->oidp[i], class_oid, X_LOCK);
	}
    }
  while (n > 0);
  locator_kept_clear (thread_p, kept);

  if (!OID_ISNULL (&conflict->oid))
    {
      /* wait in the lock's queue, then give the lock back */
      if (lock_object (thread_p, &conflict->oid, class_oid, X_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}
      lock_unlock_object_donot_move_to_non2pl (thread_p, &conflict->oid, class_oid, X_LOCK);
    }
  else
    {
      error_code = logtb_wait_for_tran_end (thread_p, &conflict->writer);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  locator_child_conflict_clear (conflict);

  /* rewound first: phase 2 reads the list from where it stands */
  locator_kept_rewind (thread_p, &collected[fk_i]);
  if (++(*n_restart) == LOCATOR_CHILD_RESTART_MAX)
    {
      return locator_wait_out_collected_writers (thread_p, index, collected, fk_i, NULL);
    }
  return NO_ERROR;
}

/*
 * locator_log_child_restarts () - debug builds log one line per key whose phase 3 restarted
 */
static void
locator_log_child_restarts (const OR_FOREIGN_KEY * fkref, int n_restart)
{
#if !defined (NDEBUG)
  if (n_restart > 0)
    {
      _er_log_debug (ARG_FILE_LINE, "FK phase 3 restarts=%d fk=%s%s\n", n_restart, fkref->fkname,
		     n_restart >= LOCATOR_CHILD_RESTART_MAX ? " fallback" : "");
    }
#endif /* !NDEBUG */
}

static void
locator_kept_init (LOCATOR_KEPT_CHILDREN * kept)
{
  kept->n_held = 0;
  kept->list = NULL;
  kept->scan_open = false;
  kept->mem = NULL;
  kept->mem_cap = 0;
  kept->read_pos = 0;
  kept->n_read = 0;
  kept->mem_limit = 0;
  kept->no_child = false;
  kept->fails_on_child = false;
  kept->child_mode = NULL_LOCK;
  kept->inserts = NULL;
  kept->n_inserts = 0;
  kept->inserts_cap = 0;
}

static void
locator_kept_clear (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept)
{
  if (kept->scan_open)
    {
      qfile_close_scan (thread_p, &kept->scan);
    }
  if (kept->list != NULL)
    {
      qfile_close_list (thread_p, kept->list);
      qfile_destroy_list (thread_p, kept->list);
      qfile_free_list_id (kept->list);
    }
  if (kept->mem != NULL)
    {
      db_private_free_and_init (thread_p, kept->mem);
    }
  if (kept->inserts != NULL)
    {
      db_private_free_and_init (thread_p, kept->inserts);
    }
  locator_kept_init (kept);
}

/*
 * locator_kept_add () - hold the children one batch kept
 *
 * return: NO_ERROR or error code
 */
static int
locator_kept_add (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept, const OID * oids, int n)
{
  int i, error_code;

  if (n == 0)
    {
      return NO_ERROR;
    }

  if (kept->list == NULL && kept->n_held + n > kept->mem_limit && (kept->mem == NULL || kept->mem_limit > 0))
    {
      QUERY_ID query_id = qmgr_get_current_query_id (thread_p);

      if (query_id != NULL_QUERY_ID)
	{
	  TP_DOMAIN *domain = &tp_Oid_domain;
	  QFILE_TUPLE_VALUE_TYPE_LIST type_list;

	  type_list.type_cnt = 1;
	  type_list.domp = &domain;
	  kept->list = qfile_open_list (thread_p, &type_list, NULL, query_id, 0, NULL);
	  if (kept->list == NULL)
	    {
	      error_code = er_errid ();
	      return error_code == NO_ERROR ? ER_FAILED : error_code;
	    }
	  /* what memory held so far moves to the list first */
	  for (i = 0; i < kept->n_held; i++)
	    {
	      DB_VALUE value;
	      DB_VALUE *value_p = &value;

	      db_make_oid (&value, &kept->mem[i]);
	      error_code = qfile_add_values_tuple_to_list (thread_p, kept->list, &value_p, 1);
	      if (error_code != NO_ERROR)
		{
		  return error_code;
		}
	    }
	  if (kept->mem != NULL)
	    {
	      db_private_free_and_init (thread_p, kept->mem);
	      kept->mem_cap = 0;
	    }
	}
    }

  if (kept->list != NULL)
    {
      for (i = 0; i < n; i++)
	{
	  DB_VALUE value;
	  DB_VALUE *value_p = &value;

	  db_make_oid (&value, &oids[i]);
	  error_code = qfile_add_values_tuple_to_list (thread_p, kept->list, &value_p, 1);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
    }
  else
    {
      if (kept->n_held + n > kept->mem_cap)
	{
	  int cap = MAX (kept->mem_cap * 2, kept->n_held + n);
	  OID *mem = (OID *) db_private_realloc (thread_p, kept->mem, (size_t) cap * sizeof (OID));

	  if (mem == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) cap * sizeof (OID));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  kept->mem = mem;
	  kept->mem_cap = cap;
	}
      memcpy (kept->mem + kept->n_held, oids, (size_t) n * sizeof (OID));
    }
  kept->n_held += n;
  return NO_ERROR;
}

/*
 * locator_kept_read () - read the held children back, at most capacity at a time
 *
 * return: NO_ERROR or error code
 *
 *   n(out): the number read; 0 once all are read
 */
static int
locator_kept_read (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept, OID * oids, int capacity, int *n)
{
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE scan_code;
  DB_VALUE value;
  bool is_null;
  int error_code = NO_ERROR;

  *n = 0;
  if (kept->list == NULL)
    {
      *n = MIN (kept->n_held - kept->read_pos, capacity);
      if (*n > 0)
	{
	  memcpy (oids, kept->mem + kept->read_pos, (size_t) (*n) * sizeof (OID));
	}
      kept->read_pos += *n;
      kept->n_read += *n;
      return NO_ERROR;
    }

  if (!kept->scan_open)
    {
      qfile_close_list (thread_p, kept->list);
      if (qfile_open_list_scan (kept->list, &kept->scan) != NO_ERROR)
	{
	  error_code = er_errid ();
	  return error_code == NO_ERROR ? ER_FAILED : error_code;
	}
      kept->scan_open = true;
    }
  while (*n < capacity)
    {
      scan_code = qfile_scan_list_next (thread_p, &kept->scan, &tuple_record, PEEK);
      if (scan_code == S_END)
	{
	  break;
	}
      if (scan_code != S_SUCCESS)
	{
	  error_code = er_errid ();
	  error_code = (error_code == NO_ERROR ? ER_FAILED : error_code);
	  break;
	}
      error_code = qfile_slot_read_column_value (&tuple_record, 0, kept->list->type_list.domp[0], &value, false,
						 &is_null);
      if (error_code != NO_ERROR)
	{
	  break;
	}
      assert (!is_null);
      COPY_OID (&oids[(*n)++], db_get_oid (&value));
    }
  qfile_slot_clear (&tuple_record);
  kept->n_read += *n;
  return error_code;
}

/*
 * locator_kept_rewind () - read the held children again from the first
 */
static void
locator_kept_rewind (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept)
{
  if (kept->scan_open)
    {
      qfile_close_scan (thread_p, &kept->scan);
      kept->scan_open = false;
    }
  kept->read_pos = 0;
  kept->n_read = 0;
}

/*
 * locator_gathered_inserter () - the active inserter phase 1 found writing oid, or MVCCID_NULL
 */
static MVCCID
locator_gathered_inserter (const LOCATOR_KEPT_CHILDREN * kept, const OID * oid)
{
  const BTREE_FK_SEEN *entry = NULL;

  if (kept != NULL && kept->n_inserts > 0)
    {
      entry = (const BTREE_FK_SEEN *) bsearch (oid, kept->inserts, kept->n_inserts, sizeof (BTREE_FK_SEEN),
					       oid_compare);
    }
  return entry != NULL ? entry->inserter : MVCCID_NULL;
}

/*
 * locator_kept_note_inserts () - hold the inserters of the entries one scan step kept
 *
 * return: NO_ERROR or error code
 *
 * Note: locator_note_accepted () wrote the inserter of each OID at the OID's position in the step's buffer, from the
 *	 index entry the scan read, so no heap read can meet a slot reused since.
 */
static int
locator_kept_note_inserts (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * kept, const LOCATOR_RESTRICT_SNAPSHOT * rs,
			   const OID * oids, int n)
{
  int i;

  assert (n <= rs->inserters_cap);
  for (i = 0; i < n; i++)
    {
      MVCCID inserter = rs->inserters[i];

      if (inserter == MVCCID_NULL)
	{
	  continue;
	}
      if (kept->n_inserts == kept->inserts_cap)
	{
	  int cap = MAX (kept->inserts_cap * 2, 16);
	  BTREE_FK_SEEN *inserts =
	    (BTREE_FK_SEEN *) db_private_realloc (thread_p, kept->inserts, (size_t) cap * sizeof (BTREE_FK_SEEN));

	  if (inserts == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      (size_t) cap * sizeof (BTREE_FK_SEEN));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  kept->inserts = inserts;
	  kept->inserts_cap = cap;
	}
      COPY_OID (&kept->inserts[kept->n_inserts].oid, &oids[i]);
      kept->inserts[kept->n_inserts].inserter = inserter;
      kept->n_inserts++;
    }
  return NO_ERROR;
}

static void
locator_collected_free (THREAD_ENTRY * thread_p, LOCATOR_KEPT_CHILDREN * collected, int n_fk)
{
  int i;

  if (collected == NULL)
    {
      return;
    }
  for (i = 0; i < n_fk; i++)
    {
      locator_kept_clear (thread_p, &collected[i]);
    }
  db_private_free (thread_p, collected);
}

/*
 * locator_satisfies_restrict_entry () - snapshot function for a restrict check's scan in phase 1: the entries being
 *					  written, and a note in the LOCATOR_RESTRICT_SNAPSHOT of a child no other
 *					  active transaction is writing
 *
 * Note: snapshot must be the snapshot member of a LOCATOR_RESTRICT_SNAPSHOT.
 */
static MVCC_SATISFIES_SNAPSHOT_RESULT
locator_satisfies_restrict_entry (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * rec_header, MVCC_SNAPSHOT * snapshot)
{
  // *INDENT-OFF*
  static_assert (std::is_standard_layout<LOCATOR_RESTRICT_SNAPSHOT>::value,
                 "the snapshot member must share the address of LOCATOR_RESTRICT_SNAPSHOT");
  // *INDENT-ON*

  if (mvcc_satisfies_delete (thread_p, rec_header) == DELETE_RECORD_CAN_DELETE)
    {
      ((LOCATOR_RESTRICT_SNAPSHOT *) snapshot)->committed_child = true;
      return TOO_OLD_FOR_SNAPSHOT;
    }
  return locator_satisfies_child_being_written (thread_p, rec_header, snapshot);
}

/*
 * locator_scan_fk_key () - add the entries of key in one foreign key's index that snapshot accepts to into, rows
 *			      unlocked
 *
 *   lock_class(in): lock the child class for the scan, as an action on the children needs; a restrict check reads the
 *		     index alone, as btree_find_foreign_key () does
 */
static int
locator_scan_fk_key (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref, DB_VALUE * key,
		     LOCATOR_RESTRICT_SNAPSHOT * rs, bool lock_class, BTREE_ISCAN_OID_LIST * oid_list,
		     LOCATOR_KEPT_CHILDREN * into)
{
  INDX_SCAN_ID isid;
  BTREE_SCAN bt_scan;
  KEY_VAL_RANGE range;
  HFID hfid;
  int error_code;

  if (lock_class)
    {
      error_code = heap_get_class_hfid (thread_p, &fkref->self_oid, &hfid, NULL);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      error_code = heap_scancache_start (thread_p, &isid.scan_cache, &hfid, &fkref->self_oid, true, NULL);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  else
    {
      (void) heap_scancache_quick_start (&isid.scan_cache);
    }
  scan_init_index_scan (&isid, oid_list, &rs->snapshot);
  db_make_null (&range.key2);
  error_code = pr_clone_value (key, &range.key1);
  if (error_code == NO_ERROR)
    {
      error_code = pr_clone_value (key, &range.key2);
    }
  if (error_code != NO_ERROR)
    {
      /* a NULL bound would be an open range: every child of the index */
      pr_clear_value (&range.key1);
      pr_clear_value (&range.key2);
      (void) heap_scancache_end (thread_p, &isid.scan_cache);
      return error_code;
    }
  if (DB_VALUE_TYPE (key) == DB_TYPE_MIDXKEY)
    {
      range.key1.data.midxkey.domain = NULL;
      range.key2.data.midxkey.domain = NULL;
    }
  range.range = GE_LE;
  range.num_index_term = 0;
  BTREE_INIT_SCAN (&bt_scan);
  rs->n_saved = &bt_scan.n_oids_read_last_iteration;
  do
    {
      error_code =
	btree_prepare_bts (thread_p, &bt_scan, &fkref->self_btid, &isid, &range, NULL, &fkref->self_oid, NULL, NULL,
			   false, NULL);
      if (error_code == NO_ERROR)
	{
	  error_code = btree_range_scan (thread_p, &bt_scan, btree_range_scan_select_visible_oids);
	}
      if (error_code == NO_ERROR && bt_scan.n_oids_read_last_iteration > 0)
	{
	  error_code =
	    locator_kept_note_inserts (thread_p, into, rs, oid_list->oidp, bt_scan.n_oids_read_last_iteration);
	}
      if (error_code == NO_ERROR && bt_scan.n_oids_read_last_iteration > 0)
	{
	  error_code = locator_kept_add (thread_p, into, oid_list->oidp, bt_scan.n_oids_read_last_iteration);
	}
    }
  while (error_code == NO_ERROR && !BTREE_END_OF_SCAN (&bt_scan));
  rs->n_saved = NULL;
  if (into->n_inserts > 1)
    {
      qsort (into->inserts, into->n_inserts, sizeof (BTREE_FK_SEEN), oid_compare);
    }
  btree_scan_clear_key (&bt_scan);
  pr_clear_value (&range.key1);
  pr_clear_value (&range.key2);
  (void) heap_scancache_end (thread_p, &isid.scan_cache);
  return error_code;
}

/*
 * locator_check_restrict_in_place () - the restrict check of one foreign key, at its place among the actions
 *
 * return: NO_ERROR or error code
 *
 *   seen_list(in): the entries phase 1 saw being written
 *   found_oid(out): a child that keeps the parent key, locked S unless this transaction wrote it last; NULL when
 *		     there is none
 */
static int
locator_check_restrict_in_place (THREAD_ENTRY * thread_p, OR_FOREIGN_KEY * fkref, DB_VALUE * key,
				 LOCATOR_KEPT_CHILDREN * seen_list, OID * found_oid)
{
  OID *oids = NULL;
  BTREE_FK_SEEN *seen = NULL;
  int n_seen = 0, i, error_code = NO_ERROR;

  if (seen_list->n_held > 0)
    {
      oids = (OID *) db_private_alloc (thread_p, seen_list->n_held * sizeof (OID));
      seen = (BTREE_FK_SEEN *) db_private_alloc (thread_p, seen_list->n_held * sizeof (BTREE_FK_SEEN));
      if (oids == NULL || seen == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  seen_list->n_held * (sizeof (OID) + sizeof (BTREE_FK_SEEN)));
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	}
      else
	{
	  locator_kept_rewind (thread_p, seen_list);
	  error_code = locator_kept_read (thread_p, seen_list, oids, seen_list->n_held, &n_seen);
	  for (i = 0; i < n_seen; i++)
	    {
	      COPY_OID (&seen[i].oid, &oids[i]);
	      seen[i].inserter = locator_gathered_inserter (seen_list, &oids[i]);
	    }
	  qsort (seen, n_seen, sizeof (BTREE_FK_SEEN), oid_compare);
	}
    }
  if (error_code == NO_ERROR)
    {
      error_code = btree_find_foreign_key (thread_p, &fkref->self_btid, key, &fkref->self_oid, found_oid, seen, n_seen);
    }
  if (oids != NULL)
    {
      db_private_free (thread_p, oids);
    }
  if (seen != NULL)
    {
      db_private_free (thread_p, seen);
    }
  return error_code;
}

/*
 * locator_collect_children_of_key () - read what a delete-marked parent key has, and wait for its writers before any
 *					 child of the key is locked
 *
 * return: NO_ERROR or error code
 *
 *   on_update(in): the key changes (ON UPDATE actions) rather than goes (ON DELETE actions)
 *   collected_p(out): one list per foreign key of index->fk, in its order, rewound; the caller frees it. A restrict
 *		       list marked no_child had nothing that could be a child, so its check is skipped
 *   n_fk_p(out): the number of lists
 *
 *   fails_fk_p(out): the restrict foreign key whose committed child fails the statement, found in phase 1 (phase 2
 *		      is skipped) or left by a writer phase 2 waited for (phase 2 stops there); -1 when there is none.
 *		      If that child is gone by its check, the caller waits for the writers of the lists after it
 *		      (locator_wait_out_collected_writers ()).
 *
 * Note: the caller acts on these lists only.  A writer that publishes an entry of the key after they are read meets
 *	 the mark and waits on this transaction, so waiting for it in turn would close a cycle.
 */
static int
locator_collect_children_of_key (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key, bool on_update,
				 LOCATOR_KEPT_CHILDREN ** collected_p, int *n_fk_p, int *fails_fk_p)
{
  OR_FOREIGN_KEY *fkref;
  LOCATOR_KEPT_CHILDREN *collected;
  BTREE_ISCAN_OID_LIST oid_list;
  MVCCID *inserters;
  bool action_seen = false, fails = false;
  int n_fk = 0, fk_i, i, error_code = NO_ERROR;

  *collected_p = NULL;
  *n_fk_p = 0;
  *fails_fk_p = -1;
  for (fkref = index->fk; fkref != NULL; fkref = fkref->next)
    {
      n_fk++;
    }
  collected = (LOCATOR_KEPT_CHILDREN *) db_private_alloc (thread_p, n_fk * sizeof (LOCATOR_KEPT_CHILDREN));
  if (collected == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, n_fk * sizeof (LOCATOR_KEPT_CHILDREN));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < n_fk; i++)
    {
      locator_kept_init (&collected[i]);
      collected[i].mem_limit = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
    }
  *collected_p = collected;
  *n_fk_p = n_fk;

  oid_list.oidp = (OID *) db_private_alloc (thread_p, ISCAN_OID_BUFFER_CAPACITY);
  if (oid_list.oidp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, ISCAN_OID_BUFFER_CAPACITY);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  oid_list.oid_cnt = 0;
  oid_list.capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
  oid_list.max_oid_cnt = oid_list.capacity;
  oid_list.next_list = NULL;
  inserters = (MVCCID *) db_private_alloc (thread_p, oid_list.capacity * sizeof (MVCCID));
  if (inserters == NULL)
    {
      db_private_free_and_init (thread_p, oid_list.oidp);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, oid_list.capacity * sizeof (MVCCID));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* phase 1, no wait and no lock: every child of an action, the entries of a restrict check being written */
  for (fkref = index->fk, fk_i = 0; fkref != NULL && error_code == NO_ERROR; fkref = fkref->next, fk_i++)
    {
      int action = on_update ? fkref->upd_action : fkref->del_action;
      LOCATOR_RESTRICT_SNAPSHOT rs;

      rs.committed_child = false;
      rs.inserters = inserters;
      rs.inserters_cap = oid_list.capacity;
      rs.n_saved = NULL;
      if (action == SM_FOREIGN_KEY_CASCADE || action == SM_FOREIGN_KEY_SET_NULL)
	{
	  collected[fk_i].child_mode = X_LOCK;
	  rs.snapshot.snapshot_fnc = locator_satisfies_child_of_locked_parent;
	  error_code = locator_scan_fk_key (thread_p, fkref, key, &rs, true, &oid_list, &collected[fk_i]);
	  action_seen = true;
	  continue;
	}
      if ((action != SM_FOREIGN_KEY_RESTRICT && action != SM_FOREIGN_KEY_NO_ACTION) || LOG_CHECK_LOG_APPLIER (thread_p))
	{
	  /* the log applier skips the restrict check */
	  continue;
	}
      collected[fk_i].child_mode = S_LOCK;
      /* with no action before this check nothing can turn into a child of the key, so the scan also tells whether a
       * committed child fails the statement or there is nothing for the check to find */
      rs.snapshot.snapshot_fnc = action_seen ? locator_satisfies_child_being_written : locator_satisfies_restrict_entry;
      /* in memory only: the check reads the list whole, to look up each entry its index scan meets */
      collected[fk_i].mem_limit = INT_MAX;
      error_code = locator_scan_fk_key (thread_p, fkref, key, &rs, false, &oid_list, &collected[fk_i]);
      if (error_code != NO_ERROR)
	{
	  break;
	}
      if (!action_seen && rs.committed_child && !fails)
	{
	  fails = true;
	  *fails_fk_p = fk_i;
	}
      /* a row loaded without the check (loaddb) and committed since would not be found either */
      collected[fk_i].no_child = !action_seen && !rs.committed_child && collected[fk_i].n_held == 0;
      collected[fk_i].fails_on_child = !action_seen;
      assert (fk_i != *fails_fk_p || !collected[fk_i].no_child);
    }

  db_private_free_and_init (thread_p, oid_list.oidp);
  db_private_free_and_init (thread_p, inserters);
  if (error_code == NO_ERROR && !fails)
    {
      error_code = locator_wait_out_collected_writers (thread_p, index, collected, 0, fails_fk_p);
    }
  return error_code;
}

/*
 * locator_is_committed_child () - whether a row phase 1 gathered is, now that its writer has ended, a committed child
 *				    no other active transaction is writing
 *
 * return: NO_ERROR or error code
 *
 * Note: the restrict check in phase 3 decides; a row that moved to another key since only makes phase 2 stop early.
 */
static int
locator_is_committed_child (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, MVCCID inserter,
			    bool * committed)
{
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER header;
  SCAN_CODE scan;
  int error_code;

  *committed = false;
  heap_init_get_context (thread_p, &context, oid, class_oid, NULL, NULL, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  context.latch_mode = PGBUF_LATCH_READ;
  scan = locator_peek_last_header (thread_p, &context, &header);
  if (scan == S_ERROR && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  if (scan != S_SUCCESS)
    {
      er_clear ();
      return NO_ERROR;
    }
  *committed = (!locator_is_other_row (&header, inserter)
		&& mvcc_satisfies_delete (thread_p, &header) == DELETE_RECORD_CAN_DELETE);
  return NO_ERROR;
}

/*
 * locator_wait_out_collected_writers () - phase 2 of locator_collect_children_of_key () for the lists from from_fk_i:
 *					    wait for their writers while no child of the key is locked
 *
 * return: NO_ERROR or error code
 *
 *   fails_fk_p(out): when a writer's end leaves a committed child in a list that fails on one, that list, and the
 *		      waits stop there: the statement fails without the writers after it, one of which may be waiting
 *		      on our mark. NULL to wait for every writer.
 *
 * Note: the lists are waited for in order, one writer at a time, so a committed child is seen only after the writer
 *	 waited for before it has ended. If that writer is waiting on our mark, the cycle stays.
 */
static int
locator_wait_out_collected_writers (THREAD_ENTRY * thread_p, OR_INDEX * index, LOCATOR_KEPT_CHILDREN * collected,
				    int from_fk_i, int *fails_fk_p)
{
  OR_FOREIGN_KEY *fkref;
  OID *oids;
  int capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
  int fk_i, i, n, error_code = NO_ERROR;

  for (fkref = index->fk, fk_i = 0, n = 0; fkref != NULL; fkref = fkref->next, fk_i++)
    {
      n += (fk_i >= from_fk_i) ? collected[fk_i].n_held : 0;
    }
  if (n == 0)
    {
      return NO_ERROR;
    }
  oids = (OID *) db_private_alloc (thread_p, ISCAN_OID_BUFFER_CAPACITY);
  if (oids == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, ISCAN_OID_BUFFER_CAPACITY);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (fkref = index->fk, fk_i = 0; fkref != NULL && error_code == NO_ERROR; fkref = fkref->next, fk_i++)
    {
      if (fk_i < from_fk_i)
	{
	  continue;
	}
      do
	{
	  error_code = locator_kept_read (thread_p, &collected[fk_i], oids, capacity, &n);
	  for (i = 0; error_code == NO_ERROR && i < n; i++)
	    {
	      MVCCID inserter = locator_gathered_inserter (&collected[fk_i], &oids[i]);
	      bool committed = false;

	      error_code =
		locator_wait_out_child_writer (thread_p, &oids[i], &fkref->self_oid, collected[fk_i].child_mode,
					       inserter);
	      if (error_code == NO_ERROR && fails_fk_p != NULL && collected[fk_i].fails_on_child)
		{
		  error_code = locator_is_committed_child (thread_p, &oids[i], &fkref->self_oid, inserter, &committed);
		}
	      if (committed)
		{
		  assert (!collected[fk_i].no_child);
		  *fails_fk_p = fk_i;
		  locator_kept_rewind (thread_p, &collected[fk_i]);
		  db_private_free_and_init (thread_p, oids);
		  return NO_ERROR;
		}
	    }
	}
      while (error_code == NO_ERROR && n > 0);
      locator_kept_rewind (thread_p, &collected[fk_i]);
    }
  db_private_free_and_init (thread_p, oids);
  return error_code;
}

/*
 * locator_start_referenced_key () - find the primary key of a class if a foreign key refers to it and the statement
 *				     changes it, and get ready to build its keys for the statement
 *
 * return: NO_ERROR or error code
 *   att_id(in): the attributes an UPDATE assigns, NULL for a DELETE
 *   rk(out): rk->pk_i is -1 when no such key; locator_end_referenced_key () ends it either way
 */
int
locator_start_referenced_key (THREAD_ENTRY * thread_p, OID * class_oid, ATTR_ID * att_id, int n_att_id,
			      LOCATOR_REFERENCED_KEY * rk)
{
  HEAP_IDX_ELEMENTS_INFO idx_info;
  OR_INDEX *index;
  int num_found, i, error_code;

  rk->pk_i = -1;
  rk->index_attrinfo.num_values = -1;
  rk->key_attrinfo.num_values = -1;
  if (locator_Dont_check_foreign_key)
    {
      return NO_ERROR;
    }
  num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &rk->index_attrinfo, &idx_info);
  if (num_found <= 0)
    {
      return num_found < 0 ? ER_FAILED : NO_ERROR;
    }
  for (i = 0; i < idx_info.num_btids; i++)
    {
      index = &rk->index_attrinfo.last_classrepr->indexes[i];
      if (index->type == BTREE_PRIMARY_KEY && index->fk != NULL && locator_index_has_attr (index, att_id, n_att_id))
	{
	  break;
	}
    }
  if (i == idx_info.num_btids)
    {
      return NO_ERROR;
    }
  rk->pk_i = i;
  /* set on every path to its use below, which -O2 cannot see through the loop */
  index = &rk->index_attrinfo.last_classrepr->indexes[rk->pk_i];

  /* index_attrinfo holds no attribute of a multi-column key: an UPDATE compares the key's own */
  if (att_id != NULL && heap_attrinfo_start_with_btid (thread_p, class_oid, &index->btid, &rk->key_attrinfo) < 0)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  return NO_ERROR;
}

/*
 * locator_end_referenced_key () - end what locator_start_referenced_key () started
 */
void
locator_end_referenced_key (THREAD_ENTRY * thread_p, LOCATOR_REFERENCED_KEY * rk)
{
  heap_attrinfo_end (thread_p, &rk->key_attrinfo);
  heap_attrinfo_end (thread_p, &rk->index_attrinfo);
  rk->pk_i = -1;
}

/*
 * locator_key_changes () - does an UPDATE give a row another referenced primary key?
 *
 * return: NO_ERROR or error code
 *   recdes(in): the row's last version
 *   new_values(in): the values the UPDATE assigns
 *   changes(out): an assigned key attribute differs from the row's, so ON UPDATE actions will run for the row
 */
int
locator_key_changes (THREAD_ENTRY * thread_p, LOCATOR_REFERENCED_KEY * rk, OID * oid, RECDES * recdes,
		     HEAP_CACHE_ATTRINFO * new_values, bool * changes)
{
  OR_INDEX *index = &rk->index_attrinfo.last_classrepr->indexes[rk->pk_i];
  HEAP_ATTRVALUE *new_value;
  int k, error_code;

  *changes = false;
  error_code = heap_attrinfo_read_dbvalues (thread_p, oid, recdes, &rk->key_attrinfo);
  for (k = 0; error_code == NO_ERROR && k < index->n_atts && !*changes; k++)
    {
      new_value = heap_attrvalue_locate (index->atts[k]->id, new_values);
      *changes = (new_value != NULL && new_value->state == HEAP_WRITTEN_ATTRVALUE
		  && tp_value_compare (heap_attrinfo_access (index->atts[k]->id, &rk->key_attrinfo),
				       &new_value->dbvalue, 0, 1) != DB_EQ);
    }
  return error_code;
}

/*
 * locator_assigns_unique_key () - does an UPDATE assign an attribute of a unique index of the class?
 *
 * return: NO_ERROR or error code
 *   assigns(out): an assigned attribute is a key attribute of a unique index
 */
int
locator_assigns_unique_key (THREAD_ENTRY * thread_p, OID * class_oid, ATTR_ID * att_id, int n_att_id, bool * assigns)
{
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_IDX_ELEMENTS_INFO idx_info;
  int num_found;

  *assigns = false;
  num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &attr_info, &idx_info);
  if (num_found <= 0)
    {
      return num_found;
    }
  *assigns = heap_attrinfo_check_unique_index (thread_p, &attr_info, att_id, n_att_id);
  heap_attrinfo_end (thread_p, &attr_info);
  return NO_ERROR;
}

/*
 * locator_children_may_be_written () - does another transaction hold IX or stronger on a class whose foreign key
 *					 refers to the key?
 */
static bool
locator_children_may_be_written (THREAD_ENTRY * thread_p, LOCATOR_REFERENCED_KEY * rk)
{
  OR_FOREIGN_KEY *fkref;

  for (fkref = rk->index_attrinfo.last_classrepr->indexes[rk->pk_i].fk; fkref != NULL; fkref = fkref->next)
    {
      if (lock_class_has_other_writer (thread_p, &fkref->self_oid))
	{
	  return true;
	}
    }
  return false;
}

/*
 * locator_wait_for_row_child_writers () - locator_wait_for_child_writers () for one row
 */
static int
locator_wait_for_row_child_writers (THREAD_ENTRY * thread_p, LOCATOR_REFERENCED_KEY * rk, const OID * row_oid,
				    const OID * class_oid, HEAP_SCANCACHE * scan_cache, bool on_update)
{
  LOCATOR_KEPT_CHILDREN *collected = NULL;
  RECDES recdes = RECDES_INITIALIZER;
  OID oid, locked_class_oid;
  BTID btid;
  DB_VALUE dbvalue, *key = NULL;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);
  SCAN_CODE scan;
  int n_fk = 0, fails_fk, error_code;

  COPY_OID (&oid, row_oid);
  COPY_OID (&locked_class_oid, class_oid);
  scan =
    locator_get_last_version_locked_at_select (thread_p, &oid, &locked_class_oid, &recdes, scan_cache,
					       HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan == S_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  if (scan != S_SUCCESS)
    {
      /* a row that is gone has no key to mark */
      return NO_ERROR;
    }
  error_code = heap_attrinfo_read_dbvalues (thread_p, &oid, &recdes, &rk->index_attrinfo);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  db_make_null (&dbvalue);
  key = heap_attrvalue_get_key (thread_p, rk->pk_i, &rk->index_attrinfo, &recdes, &btid, &dbvalue, aligned_buf, NULL,
				NULL);
  if (key == NULL)
    {
      return ER_FAILED;
    }

  error_code =
    locator_collect_children_of_key (thread_p, &rk->index_attrinfo.last_classrepr->indexes[rk->pk_i], key, on_update,
				     &collected, &n_fk, &fails_fk);
  locator_collected_free (thread_p, collected, n_fk);
  if (key == &dbvalue)
    {
      pr_clear_value (&dbvalue);
    }
  return error_code;
}

/*
 * locator_wait_for_child_writers () - phases 1 and 2 of deleting parent rows or changing their keys, before any key
 *				       is delete-marked
 *
 * return: NO_ERROR or error code
 *   oids(in): rows of the class this transaction holds X on
 *   on_update(in): the keys change rather than go
 *
 * Note: a statement that runs this before it writes any row waits here holding no child of any key. With no other
 *	 writer in any child class there is no such writer, and no key is read. The lists are dropped: the write
 *	 collects again after its mark, for the writers that came in between.
 */
int
locator_wait_for_child_writers (THREAD_ENTRY * thread_p, LOCATOR_REFERENCED_KEY * rk, const OID * oids, int n_oids,
				const OID * class_oid, HEAP_SCANCACHE * scan_cache, bool on_update)
{
  int i, error_code = NO_ERROR;

  if (n_oids == 0 || !locator_children_may_be_written (thread_p, rk))
    {
      return NO_ERROR;
    }
  /* as in locator_check_primary_key_delete (): hold vacuum back while the children are scanned */
  if (logtb_get_mvcc_snapshot (thread_p) == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  for (i = 0; i < n_oids && error_code == NO_ERROR; i++)
    {
      error_code = locator_wait_for_row_child_writers (thread_p, rk, &oids[i], class_oid, scan_cache, on_update);
    }
  return error_code;
}

/*
 * locator_check_primary_key_delete () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   fkref(in):
 *   key(in):
 */
static int
locator_check_primary_key_delete (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key)
{
  OR_FOREIGN_KEY *fkref;
  int oid_cnt, force_count, i;
  RECDES recdes;
  HEAP_SCANCACHE scan_cache;
  HFID hfid;
  bool is_upd_scan_init;
  bool lobfile_exist;
  int error_code = NO_ERROR;
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_CACHE_ATTRINFO fk_attr_info;
  DB_VALUE null_value;
  ATTR_ID *attr_ids = NULL;
  int num_attrs = 0;
  int k;
  int *keys_prefix_length = NULL;
  DB_VALUE parent_key;
  OID found_oid;
  BTREE_ISCAN_OID_LIST oid_list;
  LOCATOR_KEPT_CHILDREN kept;
  LOCATOR_CHILD_CONFLICT conflict;
  int n_restart = 0;		/* phase 3 restarts of the current key */
  bool restart_key;		/* phase 3 waited out a conflict: read the key's children again */
  int n_buffered = 0;
  LOCATOR_KEPT_CHILDREN *collected = NULL;
  int n_fk = 0, fk_i, fails_fk;
  bool more_batches;


  oid_list.oidp = NULL;
  oid_list.capacity = 0;
  locator_kept_init (&kept);
  locator_child_conflict_clear (&conflict);

  /* The child scan decides visibility without it, but building it holds vacuum back while that scan runs. */
  if (logtb_get_mvcc_snapshot (thread_p) == NULL)
    {
      error_code = er_errid ();
      return (error_code == NO_ERROR ? ER_FAILED : error_code);
    }

  parent_key = *key;

  error_code = locator_collect_children_of_key (thread_p, index, key, false, &collected, &n_fk, &fails_fk);
  if (error_code != NO_ERROR)
    {
      locator_collected_free (thread_p, collected, n_fk);
      return error_code;
    }

  db_make_null (&null_value);

  heap_attrinfo_start (thread_p, NULL, 0, NULL, &attr_info);
  heap_attrinfo_start (thread_p, NULL, 0, NULL, &fk_attr_info);

  for (fkref = index->fk, fk_i = 0; fkref != NULL; fkref = fkref->next, fk_i++)
    {
      if (fkref->del_action == SM_FOREIGN_KEY_RESTRICT || fkref->del_action == SM_FOREIGN_KEY_NO_ACTION)
	{
	  if (!LOG_CHECK_LOG_APPLIER (thread_p) && !collected[fk_i].no_child)
	    {
	      error_code = locator_check_restrict_in_place (thread_p, fkref, key, &collected[fk_i], &found_oid);
	      if (error_code != NO_ERROR)
		{
		  assert (er_errid () != NO_ERROR);
		  goto error3;
		}
	      if (!OID_ISNULL (&found_oid))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_RESTRICT, 1, fkref->fkname);
		  error_code = ER_FK_RESTRICT;
		  /* Unlock child object. */
		  lock_unlock_object_donot_move_to_non2pl (thread_p, &found_oid, &fkref->self_oid, S_LOCK);
		  goto error3;
		}
	      if (fk_i == fails_fk)
		{
		  /* the committed child that ended or skipped phase 2 is gone: wait for the writers of the lists after it */
		  error_code = locator_wait_out_collected_writers (thread_p, index, collected, fk_i + 1, &fails_fk);
		  if (error_code != NO_ERROR)
		    {
		      goto error3;
		    }
		}
	    }
	}
      else if (fkref->del_action == SM_FOREIGN_KEY_CASCADE || fkref->del_action == SM_FOREIGN_KEY_SET_NULL)
	{
	  if (collected[fk_i].n_held == 0)
	    {
	      continue;
	    }
	  /* A key built without its domain (DELETE, a partition move) gets the PK's, read once for the re-check below. */
	  if (DB_VALUE_TYPE (&parent_key) == DB_TYPE_MIDXKEY && parent_key.data.midxkey.domain == NULL)
	    {
	      parent_key.data.midxkey.domain = btree_read_key_type (thread_p, &index->btid);
	      if (parent_key.data.midxkey.domain == NULL)
		{
		  ASSERT_ERROR_AND_SET (error_code);
		  goto error3;
		}
	    }
	  if (attr_ids)
	    {
	      db_private_free_and_init (thread_p, attr_ids);
	    }
	  error_code =
	    heap_get_indexinfo_of_btid (thread_p, &fkref->self_oid, &fkref->self_btid, NULL, &num_attrs, &attr_ids,
					&keys_prefix_length, NULL, NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error3;
	    }

	  assert (num_attrs == index->n_atts);

	  /* We might check for foreign key and schema consistency problems here but we rely on the schema manager to
	   * prevent inconsistency; see do_check_fk_constraints() for details */

	  error_code = heap_get_class_hfid (thread_p, &fkref->self_oid, &hfid, NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error3;
	    }

	  if (oid_list.oidp == NULL)
	    {
	      oid_list.oidp = (OID *) db_private_alloc (thread_p, ISCAN_OID_BUFFER_CAPACITY);
	      if (oid_list.oidp == NULL)
		{
		  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, ISCAN_OID_BUFFER_CAPACITY);
		  goto error3;
		}
	      oid_list.oid_cnt = 0;
	      oid_list.capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
	      oid_list.max_oid_cnt = oid_list.capacity;
	      oid_list.next_list = NULL;
	    }

	  is_upd_scan_init = false;
	  lobfile_exist = false;
	  n_buffered = 0;
	  n_restart = 0;

	  do
	    {
	      restart_key = false;
	      error_code = locator_kept_read (thread_p, &collected[fk_i], oid_list.oidp, oid_list.capacity, &oid_cnt);
	      if (error_code != NO_ERROR)
		{
		  if (is_upd_scan_init)
		    {
		      goto error1;
		    }
		  goto error3;
		}
	      more_batches = collected[fk_i].n_read < collected[fk_i].n_held;
	      if (oid_cnt == 0)
		{
		  break;
		}

	      if (is_upd_scan_init == false)
		{
		  int op_type = -1;
		  if (fkref->del_action == SM_FOREIGN_KEY_CASCADE)
		    {
		      op_type = SINGLE_ROW_DELETE;
		    }
		  else if (fkref->del_action == SM_FOREIGN_KEY_SET_NULL)
		    {
		      op_type = SINGLE_ROW_UPDATE;
		    }
		  else
		    {
		      assert (false);
		    }
		  error_code =
		    heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &fkref->self_oid, op_type, NULL);
		  if (error_code != NO_ERROR)
		    {
		      goto error3;
		    }
		  is_upd_scan_init = true;
		  if (fkref->del_action == SM_FOREIGN_KEY_CASCADE || fkref->del_action == SM_FOREIGN_KEY_SET_NULL)
		    {
		      HEAP_ATTRVALUE *value;
		      error_code = heap_attrinfo_start (thread_p, &fkref->self_oid, -1, NULL, &attr_info);
		      if (error_code != NO_ERROR)
			{
			  goto error1;
			}
		      error_code = heap_attrinfo_start (thread_p, &fkref->self_oid, num_attrs, attr_ids, &fk_attr_info);
		      if (error_code != NO_ERROR)
			{
			  goto error1;
			}

		      for (i = 0; i < attr_info.num_values; i++)
			{
			  value = &attr_info.values[i];
			  if (value->last_attrepr->type == DB_TYPE_BFILE || value->last_attrepr->type == DB_TYPE_CFILE)
			    {
			      lobfile_exist = true;
			      break;
			    }
			}
		    }
		}

	      error_code =
		locator_keep_referring_children (thread_p, fkref, &fk_attr_info, &parent_key, &recdes, &scan_cache,
						 &collected[fk_i], oid_list.oidp, oid_cnt, &n_buffered, &conflict,
						 n_restart >= LOCATOR_CHILD_RESTART_MAX);
	      if (error_code != NO_ERROR)
		{
		  goto error1;
		}
	      if (locator_child_conflict_is_set (&conflict))
		{
		  error_code =
		    locator_wait_out_child_conflict (thread_p, index, collected, fk_i, &fkref->self_oid, &kept,
						     &oid_list, n_buffered, &conflict, &n_restart);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  n_buffered = 0;
		  restart_key = true;
		  continue;
		}

	      if (kept.n_held > 0 || more_batches)
		{
		  /* the key spans more batches: hold what this one kept until the last is read */
		  error_code = locator_kept_add (thread_p, &kept, oid_list.oidp, n_buffered);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  n_buffered = 0;
		}
	    }
	  while (restart_key || more_batches);
	  locator_log_child_restarts (fkref, n_restart);

	  /* every child of the key is decided before any is acted on: an action's cascade must not decide a sibling */
	  do
	    {
	      if (kept.n_held > 0)
		{
		  /* the key spanned more batches: act on what was held, a buffer at a time */
		  error_code = locator_kept_read (thread_p, &kept, oid_list.oidp, oid_list.capacity, &n_buffered);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		}

	      for (i = 0; i < n_buffered; i++)
		{
		  OID *oid_ptr = &(oid_list.oidp[i]);
		  bool gone;

		  /* again: a cascade of an earlier child may have changed or deleted it */
		  error_code =
		    locator_lock_gathered_child (thread_p, oid_ptr, &fkref->self_oid, &recdes, &scan_cache, &gone);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  if (gone)
		    {
		      continue;
		    }

		  if (fkref->del_action == SM_FOREIGN_KEY_CASCADE)
		    {
		      if (lobfile_exist)
			{
			  error_code = locator_delete_lob_force (thread_p, &fkref->self_oid, oid_ptr, NULL);
			}
		      if (error_code != NO_ERROR)
			{
			  goto error1;
			}

		      /* oid already locked at locator_lock_gathered_child */
		      error_code =
			locator_delete_force (thread_p, &hfid, oid_ptr, true, SINGLE_ROW_DELETE, &scan_cache,
					      &force_count, NULL, LOCATOR_LOCK_AT_SELECT);
		      if (error_code == ER_MVCC_NOT_SATISFIED_REEVALUATION)
			{
			  /* skip foreign keys that were already deleted. For example the "cross type" reference */
			  error_code = NO_ERROR;
			}
		      else if (error_code != NO_ERROR)
			{
			  if (error_code != ER_OUT_OF_VIRTUAL_MEMORY)
			    {
			      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_CANT_DELETE_INSTANCE, 1, fkref->fkname);
			    }
			  goto error1;
			}
		    }
		  else if (fkref->del_action == SM_FOREIGN_KEY_SET_NULL)
		    {
		      error_code = heap_attrinfo_clear_dbvalues (&attr_info);
		      if (error_code != NO_ERROR)
			{
			  goto error1;
			}
		      for (k = 0; k < num_attrs; ++k)
			{
			  error_code = heap_attrinfo_set (oid_ptr, attr_ids[k], &null_value, &attr_info);
			  if (error_code != NO_ERROR)
			    {
			      goto error1;
			    }
			}
		      /* oid already locked at locator_lock_gathered_child */
		      error_code =
			locator_attribute_info_force (thread_p, &hfid, oid_ptr, &attr_info, attr_ids, index->n_atts,
						      LC_FLUSH_UPDATE, SINGLE_ROW_UPDATE, &scan_cache, &force_count,
						      false, REPL_INFO_TYPE_RBR_NORMAL, DB_NOT_PARTITIONED_CLASS, NULL,
						      NULL, NULL, UPDATE_INPLACE_NONE, &recdes, LOCATOR_LOCK_AT_SELECT);
		      if (error_code != NO_ERROR)
			{
			  if (error_code == ER_MVCC_NOT_SATISFIED_REEVALUATION)
			    {
			      error_code = NO_ERROR;
			    }
			  else
			    {
			      goto error1;
			    }
			}
		    }
		  else
		    {
		      assert (false);
		    }
		}
	    }
	  while (kept.n_held > 0 && n_buffered > 0);
	  locator_kept_clear (thread_p, &kept);

	  if (is_upd_scan_init)
	    {
	      heap_scancache_end_modify (thread_p, &scan_cache);
	      if (fkref->del_action == SM_FOREIGN_KEY_CASCADE || fkref->del_action == SM_FOREIGN_KEY_SET_NULL)
		{
		  heap_attrinfo_end (thread_p, &attr_info);
		  heap_attrinfo_end (thread_p, &fk_attr_info);
		}
	    }

	}
      else
	{
	  assert (false);
	}
    }

end:
  locator_collected_free (thread_p, collected, n_fk);
  if (oid_list.oidp)
    {
      db_private_free_and_init (thread_p, oid_list.oidp);
    }
  locator_kept_clear (thread_p, &kept);
  if (attr_ids)
    {
      db_private_free_and_init (thread_p, attr_ids);
    }
  if (keys_prefix_length)
    {
      db_private_free_and_init (thread_p, keys_prefix_length);
    }

  return error_code;

error1:
  heap_scancache_end_modify (thread_p, &scan_cache);

error3:
  heap_attrinfo_end (thread_p, &attr_info);
  heap_attrinfo_end (thread_p, &fk_attr_info);

  goto end;
}

/*
 * locator_check_primary_key_update () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   index(in):
 *   key(in):
 *   upd_oid(in): the row whose key the UPDATE changes in place; NULL on a partition move
 *   upd_recdes(in): the record the UPDATE writes for upd_oid
 */
static int
locator_check_primary_key_update (THREAD_ENTRY * thread_p, OR_INDEX * index, DB_VALUE * key, const OID * upd_oid,
				  RECDES * upd_recdes)
{
  OR_FOREIGN_KEY *fkref;
  int oid_cnt, force_count, i;
  RECDES recdes;
  HEAP_SCANCACHE scan_cache;
  HFID hfid;
  bool is_upd_scan_init;
  int error_code = NO_ERROR;
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_CACHE_ATTRINFO fk_attr_info;
  DB_VALUE null_value;
  ATTR_ID *attr_ids = NULL;
  int num_attrs = 0;
  int k;
  int *keys_prefix_length = NULL;
  DB_VALUE parent_key;
  OID found_oid;
  BTREE_ISCAN_OID_LIST oid_list;
  LOCATOR_KEPT_CHILDREN kept;
  LOCATOR_CHILD_CONFLICT conflict;
  int n_restart = 0;		/* phase 3 restarts of the current key */
  bool restart_key;		/* phase 3 waited out a conflict: read the key's children again */
  int n_buffered = 0;
  LOCATOR_KEPT_CHILDREN *collected = NULL;
  int n_fk = 0, fk_i, fails_fk;
  bool more_batches;


  oid_list.oidp = NULL;
  oid_list.capacity = 0;
  locator_kept_init (&kept);
  locator_child_conflict_clear (&conflict);

  /* The child scan decides visibility without it, but building it holds vacuum back while that scan runs. */
  if (logtb_get_mvcc_snapshot (thread_p) == NULL)
    {
      error_code = er_errid ();
      return (error_code == NO_ERROR ? ER_FAILED : error_code);
    }

  parent_key = *key;

  error_code = locator_collect_children_of_key (thread_p, index, key, true, &collected, &n_fk, &fails_fk);
  if (error_code != NO_ERROR)
    {
      locator_collected_free (thread_p, collected, n_fk);
      return error_code;
    }

  db_make_null (&null_value);
  heap_attrinfo_start (thread_p, NULL, 0, NULL, &attr_info);
  heap_attrinfo_start (thread_p, NULL, 0, NULL, &fk_attr_info);

  for (fkref = index->fk, fk_i = 0; fkref != NULL; fkref = fkref->next, fk_i++)
    {
      if (fkref->upd_action == SM_FOREIGN_KEY_RESTRICT || fkref->upd_action == SM_FOREIGN_KEY_NO_ACTION)
	{
	  if (!LOG_CHECK_LOG_APPLIER (thread_p) && !collected[fk_i].no_child)
	    {
	      error_code = locator_check_restrict_in_place (thread_p, fkref, key, &collected[fk_i], &found_oid);
	      if (error_code != NO_ERROR)
		{
		  assert (er_errid () != NO_ERROR);
		  goto error3;
		}
	      if (!OID_ISNULL (&found_oid))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_RESTRICT, 1, fkref->fkname);
		  error_code = ER_FK_RESTRICT;
		  /* Unlock child object. */
		  lock_unlock_object_donot_move_to_non2pl (thread_p, &found_oid, &fkref->self_oid, S_LOCK);
		  goto error3;
		}
	      if (fk_i == fails_fk)
		{
		  /* the committed child that ended or skipped phase 2 is gone: wait for the writers of the lists after it */
		  error_code = locator_wait_out_collected_writers (thread_p, index, collected, fk_i + 1, &fails_fk);
		  if (error_code != NO_ERROR)
		    {
		      goto error3;
		    }
		}
	    }
	}
      else if (fkref->upd_action == SM_FOREIGN_KEY_CASCADE || fkref->upd_action == SM_FOREIGN_KEY_SET_NULL)
	{
	  if (collected[fk_i].n_held == 0)
	    {
	      continue;
	    }
	  /* A key built without its domain (DELETE, a partition move) gets the PK's, read once for the re-check below. */
	  if (DB_VALUE_TYPE (&parent_key) == DB_TYPE_MIDXKEY && parent_key.data.midxkey.domain == NULL)
	    {
	      parent_key.data.midxkey.domain = btree_read_key_type (thread_p, &index->btid);
	      if (parent_key.data.midxkey.domain == NULL)
		{
		  ASSERT_ERROR_AND_SET (error_code);
		  goto error3;
		}
	    }
	  if (attr_ids)
	    {
	      db_private_free_and_init (thread_p, attr_ids);
	    }
	  error_code =
	    heap_get_indexinfo_of_btid (thread_p, &fkref->self_oid, &fkref->self_btid, NULL, &num_attrs, &attr_ids,
					&keys_prefix_length, NULL, NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error3;
	    }

	  assert (num_attrs == index->n_atts);

	  /* We might check for foreign key and schema consistency problems here but we rely on the schema manager to
	   * prevent inconsistency; see do_check_fk_constraints() for details */

	  error_code = heap_get_class_hfid (thread_p, &fkref->self_oid, &hfid, NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error3;
	    }

	  if (oid_list.oidp == NULL)
	    {
	      oid_list.oidp = (OID *) db_private_alloc (thread_p, ISCAN_OID_BUFFER_CAPACITY);
	      if (oid_list.oidp == NULL)
		{
		  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, ISCAN_OID_BUFFER_CAPACITY);
		  goto error3;
		}
	      oid_list.capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
	      oid_list.max_oid_cnt = oid_list.capacity;
	      oid_list.oid_cnt = 0;
	      oid_list.next_list = NULL;
	    }

	  is_upd_scan_init = false;
	  n_buffered = 0;
	  n_restart = 0;

	  do
	    {
	      restart_key = false;
	      error_code = locator_kept_read (thread_p, &collected[fk_i], oid_list.oidp, oid_list.capacity, &oid_cnt);
	      if (error_code != NO_ERROR)
		{
		  if (is_upd_scan_init)
		    {
		      goto error1;
		    }
		  goto error3;
		}
	      more_batches = collected[fk_i].n_read < collected[fk_i].n_held;
	      if (oid_cnt == 0)
		{
		  break;
		}

	      if (is_upd_scan_init == false)
		{
		  error_code =
		    heap_scancache_start_modify (thread_p, &scan_cache, &hfid, &fkref->self_oid, SINGLE_ROW_UPDATE,
						 NULL);
		  if (error_code != NO_ERROR)
		    {
		      goto error3;
		    }
		  is_upd_scan_init = true;
		  error_code = heap_attrinfo_start (thread_p, &fkref->self_oid, -1, NULL, &attr_info);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  error_code = heap_attrinfo_start (thread_p, &fkref->self_oid, num_attrs, attr_ids, &fk_attr_info);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		}

	      error_code =
		locator_keep_referring_children (thread_p, fkref, &fk_attr_info, &parent_key, &recdes, &scan_cache,
						 &collected[fk_i], oid_list.oidp, oid_cnt, &n_buffered, &conflict,
						 n_restart >= LOCATOR_CHILD_RESTART_MAX);
	      if (error_code != NO_ERROR)
		{
		  goto error1;
		}
	      if (locator_child_conflict_is_set (&conflict))
		{
		  error_code =
		    locator_wait_out_child_conflict (thread_p, index, collected, fk_i, &fkref->self_oid, &kept,
						     &oid_list, n_buffered, &conflict, &n_restart);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  n_buffered = 0;
		  restart_key = true;
		  continue;
		}

	      if (kept.n_held > 0 || more_batches)
		{
		  /* the key spans more batches: hold what this one kept until the last is read */
		  error_code = locator_kept_add (thread_p, &kept, oid_list.oidp, n_buffered);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  n_buffered = 0;
		}
	    }
	  while (restart_key || more_batches);
	  locator_log_child_restarts (fkref, n_restart);

	  /* every child of the key is decided before any is acted on: an action's cascade must not decide a sibling */
	  do
	    {
	      if (kept.n_held > 0)
		{
		  /* the key spanned more batches: act on what was held, a buffer at a time */
		  error_code = locator_kept_read (thread_p, &kept, oid_list.oidp, oid_list.capacity, &n_buffered);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		}

	      for (i = 0; i < n_buffered; i++)
		{
		  OID *oid_ptr = &(oid_list.oidp[i]);
		  bool gone, refers;

		  /* again: a cascade of an earlier child may have changed or deleted it */
		  error_code =
		    locator_lock_gathered_child (thread_p, oid_ptr, &fkref->self_oid, &recdes, &scan_cache, &gone);
		  if (error_code != NO_ERROR)
		    {
		      goto error1;
		    }
		  if (gone)
		    {
		      continue;
		    }

		  if (upd_oid != NULL && OID_EQ (oid_ptr, upd_oid))
		    {
		      /* The row is its own child, and the UPDATE's record decides: if it still refers to the key, the
		       * row keeps a value with no parent, and the UPDATE fails as the foreign key check would. */
		      error_code =
			locator_child_still_refers (thread_p, &fk_attr_info, &fkref->self_btid, oid_ptr, upd_recdes,
						    &parent_key, &refers);
		      if (error_code != NO_ERROR)
			{
			  goto error1;
			}
		      if (refers)
			{
			  char *val_print = pr_valstring (key);

			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_INVALID, 2, fkref->fkname,
				  (val_print ? val_print : "unknown value"));
			  if (val_print)
			    {
			      db_private_free (thread_p, val_print);
			    }
			  error_code = ER_FK_INVALID;
			  goto error1;
			}
		      continue;
		    }

		  if ((error_code = heap_attrinfo_clear_dbvalues (&attr_info)) != NO_ERROR)
		    {
		      goto error1;
		    }

		  if (fkref->upd_action == SM_FOREIGN_KEY_CASCADE)
		    {
		      /* This is not yet implemented and this code should not be reached. */
		      assert (false);
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FK_RESTRICT, 1, fkref->fkname);
		      error_code = ER_FK_RESTRICT;
		      goto error1;
		    }
		  else if (fkref->upd_action == SM_FOREIGN_KEY_SET_NULL)
		    {
		      for (k = 0; k < num_attrs; ++k)
			{
			  error_code = heap_attrinfo_set (oid_ptr, attr_ids[k], &null_value, &attr_info);
			  if (error_code != NO_ERROR)
			    {
			      goto error1;
			    }
			}
		    }
		  else
		    {
		      assert (false);
		    }
		  /* oid already locked at locator_lock_gathered_child */
		  error_code =
		    locator_attribute_info_force (thread_p, &hfid, oid_ptr, &attr_info, attr_ids, index->n_atts,
						  LC_FLUSH_UPDATE, SINGLE_ROW_UPDATE, &scan_cache, &force_count, false,
						  REPL_INFO_TYPE_RBR_NORMAL, DB_NOT_PARTITIONED_CLASS, NULL, NULL, NULL,
						  UPDATE_INPLACE_NONE, &recdes, LOCATOR_LOCK_AT_SELECT);
		  if (error_code != NO_ERROR)
		    {
		      if (error_code == ER_MVCC_NOT_SATISFIED_REEVALUATION)
			{
			  error_code = NO_ERROR;
			}
		      else
			{
			  goto error1;
			}
		    }
		}
	    }
	  while (kept.n_held > 0 && n_buffered > 0);
	  locator_kept_clear (thread_p, &kept);

	  if (is_upd_scan_init)
	    {
	      heap_scancache_end_modify (thread_p, &scan_cache);
	      heap_attrinfo_end (thread_p, &attr_info);
	      heap_attrinfo_end (thread_p, &fk_attr_info);
	    }

	}
      else
	{
	  assert (false);
	}
    }

end:
  locator_collected_free (thread_p, collected, n_fk);
  if (oid_list.oidp)
    {
      db_private_free_and_init (thread_p, oid_list.oidp);
    }
  locator_kept_clear (thread_p, &kept);
  if (attr_ids)
    {
      db_private_free_and_init (thread_p, attr_ids);
    }
  if (keys_prefix_length)
    {
      db_private_free_and_init (thread_p, keys_prefix_length);
    }

  return error_code;

error1:
  heap_scancache_end_modify (thread_p, &scan_cache);

error3:
  heap_attrinfo_end (thread_p, &attr_info);
  heap_attrinfo_end (thread_p, &fk_attr_info);

  goto end;
}

/* *INDENT-OFF* */
/* Complete the row after destination selection, before heap/index writes.
 * Copy-area and explicit workspace inputs use the same received owner, preserving
 * LOB effects and the current header. A workspace record first gets its LOBs put
 * into the column directories (heap_relocate_workspace_lobs ()). The enclosing caller
 * keeps the owner and borrowed view alive; memory cleanup does not roll back the
 * database writes. */
static int
locator_finalize_oos_record (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES **record,
                            bool from_copyarea, bool from_workspace, heap_pending_record *pending,
                            heap_pending_record *received, RECDES *converted,
                            HEAP_SCANCACHE *scan_cache = nullptr)
{
  if ((from_copyarea || from_workspace) && catcls_Enable && !oid_is_oos_excluded_class (class_oid)
      && (*record)->length > 0)
    {
      bool needs_preparation = false;
      bool relocated = false;
      /* validates the header of a received record before anything decodes it */
      int error = heap_oos_needs_record_preparation (thread_p, class_oid, *record, &needs_preparation, scan_cache);
      if (error != NO_ERROR)
	{
	  return error;
	}
      /* A client flush can carry a BFILE/CFILE file outside the column directory of the class (CBRD-27892). The log
       * applier does not handle these files (obt_apply_assignments ()), so their paths are not on this host. */
      if (from_workspace && !LOG_CHECK_LOG_APPLIER (thread_p))
	{
	  assert (received != nullptr);
	  error = heap_relocate_workspace_lobs (thread_p, class_oid, *record, received, &relocated);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      /* a relocation rebuilt the record into RECEIVED, as a preparation does */
      if (needs_preparation && !relocated)
	{
	  error = heap_prepare_oos_record (thread_p, class_oid, *record, received);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      if (needs_preparation || relocated)
	{
	  *converted = received->get_recdes ();
	  *record = converted;
	  pending = received;
	}
      else if (heap_oos_begin_insert_publication (thread_p) != S_SUCCESS)
	{
	  return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
	}
    }
  return heap_oos_finalize_record (thread_p, class_oid, *record, pending);
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
int
locator_test_finalize_oos_record (THREAD_ENTRY *thread_p, const OID *class_oid, RECDES **record,
                                bool from_copyarea, heap_pending_record *pending,
                                heap_pending_record *received, RECDES *converted, bool from_workspace)
{
  return locator_finalize_oos_record (thread_p, class_oid, record, from_copyarea, from_workspace,
                                    pending, received, converted);
}
#endif
/* *INDENT-ON* */

/*
 * locator_insert_force () - Insert the given object on this heap
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap where the object is going to be inserted
 *   class_oid(in/out): the class OID in which it was inserted
 *		(in case of a partitioned class: it will hold the class OID of
 *		 the actual partition in which the record was inserted)
 *   oid(in/out): The new object identifier
 *   recdes(in): The object in disk format
 *   has_index(in): false if we now for sure that there is not any index on the
 *              instances of the class, or if the record must get no index key;
 *              false skips the whole locator_add_or_remove_index call (the index
 *              insert, the unique statistics and the replication of the keys)
 *              and the foreign key check.
 *   op_type(in):
 *   scan_cache(in/out): Scan cache used to estimate the best space pages
 *              between heap changes.
 *   force_count(in):
 *   pruning_type(in): type of pruning that should be performed
 *   pcontext(in): partition pruning context
 *   func_preds(in): cached function index expressions
 *   force_in_place:
 *   home_hint_p(in): if not NULL, the heap page watcher to use as the insertion target
 *   force_flags(in): bitwise OR of LOCATOR_FORCE_FLAG values adjusting the force behavior
 *
 * Note: The given object is inserted on this heap and all appropriate
 *              index entries are inserted.
 */
int
locator_insert_force (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid, OID * oid, RECDES * recdes, int has_index,
		      int op_type, HEAP_SCANCACHE * scan_cache, int *force_count, int pruning_type,
		      PRUNING_CONTEXT * pcontext, FUNC_PRED_UNPACK_INFO * func_preds,
		      UPDATE_INPLACE_STYLE force_in_place, PGBUF_WATCHER * home_hint_p, int force_flags,
		      bool from_copyarea, heap_pending_record * pending)
{
  /* *INDENT-OFF* */
  std::optional<heap_pending_record> received;
  RECDES converted;
  /* *INDENT-ON* */
#if 0				/* TODO - dead code; do not delete me */
  OID rep_dir = { NULL_PAGEID, NULL_SLOTID, NULL_VOLID };
#endif
  bool isold_object;		/* Make sure that this is an old object */
  RECDES new_recdes;
  bool is_cached = false;
  LC_COPYAREA *cache_attr_copyarea = NULL;
  int error_code = NO_ERROR;
  OID real_class_oid;
  HFID real_hfid;
  HEAP_SCANCACHE *local_scan_cache = NULL;
  FUNC_PRED_UNPACK_INFO *local_func_preds = NULL;
  HEAP_OPERATION_CONTEXT context;
  bool skip_checking_fk;
  bool has_BU_lock = (force_flags & LC_FORCE_FLAG_HAS_BU_LOCK) != 0;
  bool dont_check_fk = (force_flags & LC_FORCE_FLAG_DONT_CHECK_FK) != 0;
  bool use_bulk_logging = (force_flags & LC_FORCE_FLAG_BULK_LOGGING) != 0;
  bool from_workspace = (force_flags & LC_FORCE_FLAG_FROM_WORKSPACE) != 0;
  RECDES lob_recdes;
  LC_COPYAREA *lob_area = NULL;
  OID lob_inst_oid;

  assert (class_oid != NULL);
  assert (!OID_ISNULL (class_oid));
  assert (!OID_IS_ROOTOID (class_oid));

  /* an INSERT takes no row write lock on the new row; it is a write all the same */
  lock_deferred_wake_on_row_write (thread_p);

  HFID_COPY (&real_hfid, hfid);
  COPY_OID (&real_class_oid, class_oid);

  local_scan_cache = scan_cache;
  local_func_preds = func_preds;

  if (pruning_type != DB_NOT_PARTITIONED_CLASS)
    {
      OID superclass_oid;
      int granted;
      /* Perform partition pruning on the given class */
      error_code =
	partition_prune_insert (thread_p, class_oid, recdes, scan_cache, pcontext, pruning_type, &real_class_oid,
				&real_hfid, &superclass_oid, pending);
      if (error_code != NO_ERROR)
	{
	  goto error2;
	}
      if (!OID_ISNULL (&superclass_oid))
	{
	  /* Loader workers borrow the destination BU locks acquired by their session. */
	  granted = has_BU_lock && lock_has_lock_on_object (&real_class_oid, oid_Root_class_oid, BU_LOCK)
	    ? LK_GRANTED : lock_subclass (thread_p, &real_class_oid, &superclass_oid, IX_LOCK, LK_UNCOND_LOCK);
	  if (granted != LK_GRANTED)
	    {
	      assert (er_errid () != NO_ERROR);
	      error_code = er_errid ();
	      if (error_code == NO_ERROR)
		{
		  error_code = ER_FAILED;
		}
	      goto error2;
	    }
	  if (pcontext != NULL)
	    {
	      /* The scan_cache above is started for the partitioned class, not for the actual partition in which we
	       * will be performing the insert. See if we already have a scan_cache structure created for the target
	       * partition and use that one instead of the one supplied to this function */
	      PRUNING_SCAN_CACHE *ins_cache = NULL;
	      bool has_func_idx = (func_preds != NULL);

	      ins_cache =
		locator_get_partition_scancache (pcontext, &real_class_oid, &real_hfid, op_type, has_func_idx);
	      if (ins_cache == NULL)
		{
		  assert (er_errid () != NO_ERROR);
		  error_code = er_errid ();
		  if (error_code == NO_ERROR)
		    {
		      error_code = ER_FAILED;
		    }
		  goto error2;
		}
	      local_func_preds = ins_cache->func_index_pred;
	      local_scan_cache = &ins_cache->scan_cache;
	    }
	  else
	    {
	      /* disable function indexes optimization if we don't have access to a pruning context */
	      local_func_preds = NULL;
	    }
	}
      else
	{
	  /* class_oid was not a partitioned class. This can happen if, for example, this is a request from HA. In this
	   * which case class_oid already points to the designated partition */
	  assert_release (OID_EQ (class_oid, &real_class_oid));
	}
    }

  if (force_in_place == UPDATE_INPLACE_OLD_MVCCID)
    {
      REPR_ID rep;

      /* insert due to redistribute partition data - set the correct representation id of the new class */

      rep = heap_get_class_repr_id (thread_p, &real_class_oid);
      if (rep == 0)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto error2;
	}
      (void) or_replace_rep_id (recdes, rep);

      /* Redistribution moves a row to another class, and an Internal LOB attribute of that row still names a
       * chunk chain of the class it came from -- a chain that goes away with the old partition. Re-create it
       * in the class the row is actually being inserted into, so the new record owns its own chain. */
      OID_SET_NULL (&lob_inst_oid);
      error_code =
	locator_resolve_internal_lob_dml_slots (thread_p, &real_class_oid, &lob_inst_oid, recdes, false, false,
						&lob_recdes, &lob_area, pending);
      if (error_code != NO_ERROR)
	{
	  goto error2;
	}
      if (lob_area != NULL)
	{
	  MVCC_REC_HEADER mvcc_header, rebuilt_header;

	  /* The rebuilt record only has a fresh insert header. The moved row keeps its own: its insert id, and the
	   * delete id of a row vacuum could not remove yet, which must not come back to life in the new partition. */
	  if (or_mvcc_get_header (recdes, &mvcc_header) != NO_ERROR
	      || or_mvcc_get_header (&lob_recdes, &rebuilt_header) != NO_ERROR)
	    {
	      error_code = ER_FAILED;
	      goto error2;
	    }
	  mvcc_header.mvcc_flag = ((mvcc_header.mvcc_flag & OR_RECORD_MVCC_FLAG_MASK)
				   | (rebuilt_header.mvcc_flag & ~OR_RECORD_MVCC_FLAG_MASK));
	  error_code = or_mvcc_set_header (&lob_recdes, &mvcc_header);
	  if (error_code != NO_ERROR)
	    {
	      goto error2;
	    }
	  recdes = &lob_recdes;
	  /* the rebuilt record already holds all its chains: finalize only validates it */
	  pending = NULL;
	  from_copyarea = false;
	  from_workspace = false;
	}
    }

  /* *INDENT-OFF* */
  if (from_copyarea || from_workspace)
    {
      received.emplace (thread_p);
    }
  error_code = locator_finalize_oos_record (thread_p, &real_class_oid, &recdes, from_copyarea, from_workspace,
					    pending, received ? &*received : nullptr, &converted, local_scan_cache);
  /* *INDENT-ON* */
  if (error_code != NO_ERROR)
    {
      goto error2;
    }

  *force_count = 0;

  /*
   * This is a new object. The object must be locked in exclusive mode,
   * once its OID is assigned. We just do it for the classes, the new
   * instances are not locked since another client cannot get to them,
   * in any way. How can a client know their OIDs
   */

  /* insert object and lock it */

  assert (!OID_IS_ROOTOID (&real_class_oid));

  /* adjust recdes type (if we got here it should be REC_HOME or REC_BIGONE; REC_BIGONE is detected and handled in
   * heap_insert_logical */
  recdes->type = REC_HOME;

  /* prepare context */
  heap_create_insert_context (&context, &real_hfid, &real_class_oid, recdes, local_scan_cache);
  context.update_in_place = force_in_place;
  context.is_bulk_op = has_BU_lock;
  context.use_bulk_logging = use_bulk_logging;

  /* execute insert */
  if (heap_insert_logical (thread_p, &context, home_hint_p) != NO_ERROR)
    {
      /*
       * Problems inserting the object...Maybe, the transaction should be
       * aborted by the caller...Quit..
       */
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      if (error_code == NO_ERROR)
	{
	  error_code = ER_FAILED;
	}
      goto error2;
    }
  COPY_OID (oid, &context.res_oid);

#if 0				/* TODO - dead code; do not delete me */
  if (OID_IS_ROOTOID (&real_class_oid))
    {
      assert (false);		/* is impossible */

      /*
       * A CLASS: Add the classname to class_OID entry and add the class
       *          to the catalog.
       *          Update the classname table.
       *          Remove XASL cache entries which is relevant with that class.
       */

      classname = or_class_name (recdes);
      assert (classname != NULL);
      assert (strlen (classname) < 255);

      /* Indicate new oid to classname table */
      if (locator_permoid_class_name (thread_p, classname, oid) != NO_ERROR)
	{
	  assert (false);	/* should be impossible */
	  goto error1;
	}

      if (!OID_IS_ROOTOID (oid))
	{
	  HEAP_OPERATION_CONTEXT update_context;
	  char *rep_dir_offset;

	  or_class_rep_dir (recdes, &rep_dir);
	  assert (OID_ISNULL (&rep_dir));

	  if (catalog_insert (thread_p, recdes, oid, &rep_dir) < 0)
	    {
	      /*
	       * There is an error inserting the hash entry or catalog
	       * information. Maybe, the transaction should be aborted by
	       * the caller...Quit
	       */
	      assert (er_errid () != NO_ERROR);
	      error_code = er_errid ();
	      if (error_code == NO_ERROR)
		{
		  error_code = ER_FAILED;
		}
	      goto error1;
	    }

	  assert (!OID_ISNULL (&rep_dir));

	  /* save oid of the representation directory */
	  rep_dir_offset =
	    (char *) recdes->data + OR_FIXED_ATTRIBUTES_OFFSET (recdes->data,
								ORC_CLASS_VAR_ATT_COUNT) + ORC_REP_DIR_OFFSET;

	  OR_PUT_OID (rep_dir_offset, &rep_dir);

	  heap_create_update_context (&update_context, &real_hfid, oid, &real_class_oid, recdes, local_scan_cache);
	  update_context.force_non_mvcc = true;

	  if (heap_update_logical (thread_p, &update_context) != NO_ERROR)
	    {
	      /*
	       * Problems updating the object...Maybe, the transaction should be
	       * aborted by the caller...Quit..
	       */
	      error_code = er_errid ();
	      if (error_code == NO_ERROR)
		{
		  error_code = ER_FAILED;
		}
	      goto error1;
	    }

	  assert (isold_object == true);

#if !defined(NDEBUG)
	  or_class_rep_dir (recdes, &rep_dir);
	  assert (!OID_ISNULL (&rep_dir));
#endif
	}

      if (catcls_Enable == true && catcls_insert_catalog_classes (thread_p, recdes) != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  if (error_code == NO_ERROR)
	    {
	      error_code = ER_FAILED;
	    }
	  goto error1;
	}

      /* system class do not include foreign keys, we need not check here. */
    }
  else
    {
#endif
      /*
       * AN INSTANCE: Apply the necessary index insertions
       */
      skip_checking_fk = locator_Dont_check_foreign_key || dont_check_fk;

      if (has_index
	  && locator_add_or_remove_index (thread_p, recdes, oid, &real_class_oid, true, op_type, local_scan_cache, true,
					  true, &real_hfid, local_func_preds, has_BU_lock) != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  if (error_code == NO_ERROR)
	    {
	      error_code = ER_FAILED;
	    }
	  goto error1;
	}

      /* check the foreign key constraints.  Keep this after the index insert above: the check takes no parent row
       * lock, so a parent DELETE must find this child's foreign-key entries. */
      if (has_index && !skip_checking_fk)
	{
	  error_code =
	    locator_check_foreign_key (thread_p, &real_hfid, &real_class_oid, oid, recdes, &new_recdes, &is_cached,
				       &cache_attr_copyarea, NULL, 0);
	  if (error_code != NO_ERROR)
	    {
	      goto error1;
	    }

	  if (is_cached)
	    {
	      HEAP_OPERATION_CONTEXT update_context;

	      recdes = &new_recdes;
	      /* Cache object has been updated, we need update the value again */
	      heap_create_update_context (&update_context, &real_hfid, oid, &real_class_oid, recdes, local_scan_cache,
					  UPDATE_INPLACE_CURRENT_MVCCID);
	      if (heap_update_logical (thread_p, &update_context) != NO_ERROR)
		{
		  assert (er_errid () != NO_ERROR);
		  error_code = er_errid ();
		  if (error_code == NO_ERROR)
		    {
		      error_code = ER_FAILED;
		    }
		  goto error1;
		}

	      assert (update_context.is_logical_old);
	      isold_object = update_context.is_logical_old;
	    }
	}

#if defined(ENABLE_UNUSED_FUNCTION)
      /* increase the counter of the catalog */
      locator_increase_catalog_count (thread_p, &real_class_oid);
#endif

      /* remove query result cache entries which are relevant with this class */
      if (!QFILE_IS_LIST_CACHE_DISABLED)
	{
	  if (qexec_clear_list_cache_by_class (thread_p, &real_class_oid) != NO_ERROR)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "locator_insert_force: qexec_clear_list_cache_by_class failed for class { %d %d %d }\n",
			    real_class_oid.pageid, real_class_oid.slotid, real_class_oid.volid);
	    }
	  if (!OID_EQ (&real_class_oid, class_oid))
	    {
	      qmgr_add_modified_class (thread_p, class_oid);
	    }
	  qmgr_add_modified_class (thread_p, &real_class_oid);
	}
#if 0				/* TODO - dead code; do not delete me */
    }
#endif

  *force_count = 1;

error1:
  /* update the OID of the class with the actual partition in which the object was inserted */
  COPY_OID (class_oid, &real_class_oid);
  HFID_COPY (hfid, &real_hfid);

error2:
  if (cache_attr_copyarea != NULL)
    {
      locator_free_copy_area (cache_attr_copyarea);
    }
  if (lob_area != NULL)
    {
      locator_free_copy_area (lob_area);
    }

  return error_code;
}

/*
 * locator_oos_repl_find_lob_chain () - position of the internal LOB chunk chain this transaction is rebuilding
 *				        for an attribute
 *
 * return	: index into tdes->oos_repl_lob_chains, or -1 when this attribute has none yet
 * tdes (in)	: transaction the applier is working in
 * attrid (in)	: target attribute
 */
static int
locator_oos_repl_find_lob_chain (LOG_TDES * tdes, int attrid)
{
  for (size_t i = 0; i < tdes->oos_repl_lob_chains.size (); i++)
    {
      if (tdes->oos_repl_lob_chains[i].attrid == attrid)
	{
	  return (int) i;
	}
    }

  return -1;
}

/*
 * locator_oos_repl_reject () - Refuse a replicated OOS insert with an HA generic error.
 *
 * return      : ER_HA_GENERIC_ERROR
 * reason (in) : error message argument
 */
static int
locator_oos_repl_reject (const char *reason)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, reason);
  return ER_HA_GENERIC_ERROR;
}

/*
 * locator_oos_repl_fail () - Return a failed step's error; a step that set none gets an HA generic error.
 *
 * return	   : error code
 * error_code (in) : the step's result
 * reason (in)	   : error message argument when the step set no error
 */
static int
locator_oos_repl_fail (int error_code, const char *reason)
{
  if (er_errid () == NO_ERROR)
    {
      return locator_oos_repl_reject (reason);
    }

  return error_code;
}

int
locator_oos_insert_force (THREAD_ENTRY * thread_p, OID * class_oid, RECDES * recdes, int operation, int attrid)
{
  int error_code = NO_ERROR;
  HFID hfid = HFID_INITIALIZER;
  VFID vfid = VFID_INITIALIZER;
  OID oos_oid = OID_INITIALIZER;
  bool is_internal_lob = false;
  bool inserted = false;

  /* Reject corrupt records that would underflow the payload subtractions below.  A record that is
   * exactly the header is legitimate for an internal LOB (an empty value is one header-only chunk),
   * so the stricter "payload must be non-empty" check belongs to the ordinary OOS case. */
  if (recdes->length < OOS_RECORD_HEADER_SIZE)
    {
      return locator_oos_repl_reject ("OOS replication log record shorter than header");
    }

  error_code = heap_get_class_hfid (thread_p, class_oid, &hfid, NULL);
  if (error_code != NO_ERROR)
    {
      return locator_oos_repl_fail (error_code, "failed to get class heap information for OOS replication insert");
    }

  /* Both kinds share the insert below; they differ only in the target file and, for an internal LOB node,
   * in the chain link that must be re-pointed at this node's own storage. */
  switch (operation)
    {
    case LC_FLUSH_INSERT_OOS:
      if (recdes->length <= OOS_RECORD_HEADER_SIZE)
	{
	  return locator_oos_repl_reject ("OOS replication log record carries no payload");
	}
      if (!heap_oos_find_vfid (thread_p, &hfid, &vfid, true))
	{
	  return locator_oos_repl_fail (er_errid (), "failed to find or create OOS file for replication insert");
	}
      break;

    case LC_FLUSH_INSERT_INTERNAL_LOB:
      {
	/* The master's chunk position in the OOS header is kept as is; only next_chunk_oid must become a slave OID.
	 * Chunks arrive tail-first, one chain at a time, and one value may span several xlocator_repl_force ()
	 * calls, so the previous chunk per attribute is tracked on the transaction. A NULL master link marks a
	 * value's tail and starts a new chain. */
	OOS_RECORD_HEADER master_header;
	OID slave_next_oid = OID_INITIALIZER;
	LOG_LSA slave_next_stamp = NULL_LSA;
	LOG_TDES *repl_tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
	OOS_REPL_LOB_CHAIN *chain = NULL;
	LOG_LSA chunk_identity_stamp = NULL_LSA;
	int chain_index;

	is_internal_lob = true;
	if (attrid == NULL_ATTRID)
	  {
	    return locator_oos_repl_reject ("missing target attribute for replicated LOB insert");
	  }
	if (repl_tdes == NULL)
	  {
	    return locator_oos_repl_reject ("missing transaction while applying a replicated LOB chunk");
	  }
	if (!heap_internal_lob_find_vfid (thread_p, &hfid, &vfid, true))
	  {
	    return locator_oos_repl_fail (er_errid (), "failed to find or create LOB file for replication insert");
	  }

	memcpy (&master_header, recdes->data, OOS_RECORD_HEADER_SIZE);
	chain_index = locator_oos_repl_find_lob_chain (repl_tdes, attrid);
	chain = (chain_index < 0) ? NULL : &repl_tdes->oos_repl_lob_chains[chain_index];

	if (!OID_ISNULL (&master_header.next_chunk_oid))
	  {
	    /* Verify the position rather than trust the order: the followed chunk must be in the same chain, at a
	     * higher index (not always the next one: a compressed unit leaves indexes unused); a wrong link corrupts
	     * the value silently until it is read. */
	    if (chain == NULL || chain->total_data_length != master_header.total_data_length
		|| master_header.chunk_index >= chain->last_chunk_index)
	      {
		return locator_oos_repl_reject ("replicated LOB chunk does not continue the chain applied so far");
	      }
	    slave_next_oid = chain->last_chunk_oid;
	    slave_next_stamp = chain->last_chunk_identity_stamp;
	  }

	error_code =
	  oos_chain_insert_chunk (thread_p, vfid,
				  oos_buffer (recdes->data + OOS_RECORD_HEADER_SIZE,
					      (size_t) (recdes->length - OOS_RECORD_HEADER_SIZE)),
				  master_header.total_data_length, master_header.chunk_index, slave_next_oid,
				  slave_next_stamp, oos_oid, &chunk_identity_stamp);
	if (error_code != NO_ERROR)
	  {
	    return locator_oos_repl_fail (error_code, "failed to insert replicated LOB chunk");
	  }

	/* Remember where this chunk landed: the next one links to it and the one that arrives last
	 * (chunk_index 0) is the chain head the heap record has to point at. */
	if (chain == NULL)
	  {
	    OOS_REPL_LOB_CHAIN new_chain;

	    new_chain.attrid = attrid;
	    new_chain.total_data_length = master_header.total_data_length;
	    new_chain.last_chunk_index = master_header.chunk_index;
	    COPY_OID (&new_chain.last_chunk_oid, &oos_oid);
	    new_chain.last_chunk_identity_stamp = chunk_identity_stamp;
	    repl_tdes->oos_repl_lob_chains.push_back (new_chain);
	  }
	else
	  {
	    chain->total_data_length = master_header.total_data_length;
	    chain->last_chunk_index = master_header.chunk_index;
	    COPY_OID (&chain->last_chunk_oid, &oos_oid);
	    chain->last_chunk_identity_stamp = chunk_identity_stamp;
	  }
	inserted = true;
      }
      break;

    default:
      return locator_oos_repl_reject ("unexpected operation for OOS replication insert");
    }

  if (!inserted)
    {
      oos_buffer payload (recdes->data + OOS_RECORD_HEADER_SIZE, (size_t) (recdes->length - OOS_RECORD_HEADER_SIZE));
      error_code = oos_insert (thread_p, vfid, payload, oos_oid);
    }
  if (error_code != NO_ERROR)
    {
      return locator_oos_repl_fail (error_code, "failed to insert OOS record during replication apply");
    }

  /* oos_insert publishes the applied OID itself, and a multi-chunk record also publishes a null boundary
   * marker, so pair every newly published entry with this record's target attribute. */
  thread_p->pair_oos_oids (thread_p->oos_oids.size (), attrid, is_internal_lob);

  return error_code;
}

/*
 * locator_repl_log_oos_inserts () - Log a replication record for every OID this row's OOS inserts published.
 *
 * return : error code
 * thread_p (in)  : thread entry
 * class_oid (in) : class of the row
 * key (in)	  : replication key of the row
 * index (in)	  : replication key index
 */
static int
locator_repl_log_oos_inserts (THREAD_ENTRY * thread_p, const OID * class_oid, DB_VALUE * key, const OR_INDEX * index)
{
  int error_code;

  if (!thread_p->oos_tracking_is_paired ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "inconsistent OOS replication tracking metadata");
      return ER_HA_GENERIC_ERROR;
    }

  for (int i = 0; i < (int) thread_p->oos_oids.size (); i++)
    {
      LOG_RCVINDEX oos_repl_rcvindex;

      oos_repl_rcvindex = locator_oos_repl_rcvindex (thread_p->oos_oids[i], thread_p->oos_is_internal_lob[i]);
      error_code =
	repl_log_insert_oos (thread_p, class_oid, &thread_p->oos_oids[i].oid, oos_repl_rcvindex, key, index,
			     REPL_INFO_TYPE_RBR_NORMAL, thread_p->oos_attrids[i]);
      if (error_code != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  return error_code;
	}
    }

  return NO_ERROR;
}

/*
 * locator_move_record () - relocate a record from a partitioned class
 * return : error code or NO_ERROR
 * thread_p (in)	: caller thread
 * old_hfid (in)	: source location of the record
 * old_class_oid (in)	: class owning the record
 * obj_oid (in)		: record OID
 * new_class_oid (in)	: destination class
 * new_class_hfid (in)	: destination hfid
 * recdes (in)		: record
 * scan_cache (in)	: scan cache
 * op_type (in)		: operation type
 * has_index (in)	: true if the class has indexes
 * force_count (in/out)	:
 * context(in)	        : pruning context
 * mvcc_reev_data(in)	: MVCC reevaluation data
 * lock_policy(in)	: where the row lock is taken and how long it is kept
 * from_workspace (in)	: true when recdes is a serialized workspace object (OOS demotion applies at insert)
 *
 * Note: this function calls locator_delete_force on the current object oid
 * and locator_insert_force for the RECDES it receives. The record has already
 * been set to be used by the receiving class when it went through the pruning
 * algorithm (see function partition_find_partition_for_record)
 */
static int
locator_move_record (THREAD_ENTRY * thread_p, HFID * old_hfid, OID * old_class_oid, OID * obj_oid, OID * new_class_oid,
		     HFID * new_class_hfid, RECDES * recdes, HEAP_SCANCACHE * scan_cache, int op_type, int has_index,
		     int *force_count, PRUNING_CONTEXT * context, MVCC_REEV_DATA * mvcc_reev_data,
		     LOCATOR_LOCK_POLICY lock_policy, bool from_copyarea, heap_pending_record * pending,
		     bool from_workspace)
{
  int error = NO_ERROR;
  OID new_obj_oid;

  assert (!OID_IS_ROOTOID (old_class_oid));
  assert (!OID_IS_ROOTOID (new_class_oid));

  if (context != NULL)
    {
      /* setup a PRUNING_SCAN_CACHE object for this class */
      HEAP_SCANCACHE *insert_cache = NULL;
      PRUNING_SCAN_CACHE *ins_cache = NULL;
      ins_cache = locator_get_partition_scancache (context, new_class_oid, new_class_hfid, op_type, false);
      if (ins_cache == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  return (error != NO_ERROR) ? error : ER_FAILED;
	}

      insert_cache = &ins_cache->scan_cache;

      error =
	locator_insert_force (thread_p, new_class_hfid, new_class_oid, &new_obj_oid, recdes, has_index, op_type,
			      insert_cache, force_count, context->pruning_type, NULL, NULL, UPDATE_INPLACE_NONE, NULL,
			      from_workspace ? LC_FORCE_FLAG_FROM_WORKSPACE : LC_FORCE_FLAG_NONE,
			      from_copyarea, pending);
    }
  else
    {
      HEAP_SCANCACHE insert_cache;

      error =
	locator_start_force_scan_cache (thread_p, &insert_cache, new_class_hfid, new_class_oid, SINGLE_ROW_INSERT);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* insert the new record */
      error =
	locator_insert_force (thread_p, new_class_hfid, new_class_oid, &new_obj_oid, recdes, has_index, op_type,
			      &insert_cache, force_count, DB_NOT_PARTITIONED_CLASS, NULL, NULL, UPDATE_INPLACE_NONE,
			      NULL, from_workspace ? LC_FORCE_FLAG_FROM_WORKSPACE : LC_FORCE_FLAG_NONE,
			      from_copyarea, pending);
      heap_scancache_end (thread_p, &insert_cache);
    }

  if (error != NO_ERROR)
    {
      return error;
    }

  /* delete this record from the class it currently resides in */
  error =
    locator_delete_force_for_moving (thread_p, old_hfid, obj_oid, true, op_type, scan_cache, force_count,
				     mvcc_reev_data, &new_obj_oid, new_class_oid, lock_policy);
  if (error != NO_ERROR)
    {
      return error;
    }

  COPY_OID (obj_oid, &new_obj_oid);

  return NO_ERROR;
}

/*
 * locator_delete_orphan_internal_lobs () - Delete the Internal LOB chains of a client record whose insert failed:
 *   adopted before the force, they survive its abort and have no other owner. Called after that abort, or the
 *   deletes would be undone with it.
 */
static int
locator_delete_orphan_internal_lobs (THREAD_ENTRY * thread_p, const OID * class_oid,
				     const HEAP_OOS_REFERENCE_VECTOR & refs)
{
  VFID lob_vfid = VFID_INITIALIZER;
  int error_code;

  for (size_t i = 0; i < refs.size (); i++)
    {
      const heap_oos_reference & ref = refs[i];
      INTERNAL_LOB_LOCATOR locator;

      if (!TP_IS_LOB_TYPE (ref.type))
	{
	  continue;
	}
      if (VFID_ISNULL (&lob_vfid))
	{
	  error_code = heap_internal_lob_get_class_vfid (thread_p, class_oid, &lob_vfid);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      locator.oid = ref.ref.head_oid;
      locator.identity_stamp = ref.ref.identity_stamp;
      locator.length = ref.disk_length;
      error_code = internal_lob_delete (thread_p, lob_vfid, locator, true);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  return NO_ERROR;
}

/*
 * locator_delete_moved_internal_lob_intermediates () - Drop the Internal LOB chains a partition-moving UPDATE
 *                                                      made in the source class, once copied to the destination.
 *   return: error code
 *   class_oid(in): class the new record image was built for (its LOB file holds the intermediates)
 *   hfid(in): that class's heap
 *   oid(in): the row being moved; its current image tells which chains pre-date this statement
 *   new_recdes(in): the image this statement produced, already cloned into the destination
 *   scan_cache(in): scan cache for reading the row's current image
 *   is_prepared(in): new_recdes still holds deferred (not yet written) OOS values
 *
 * A chain in new_recdes but not in the row's current image was made by this statement, and is unreachable once
 * the destination has its own copy.
 */
static int
locator_delete_moved_internal_lob_intermediates (THREAD_ENTRY * thread_p, const OID * class_oid, const HFID * hfid,
						 const OID * oid, const RECDES * new_recdes,
						 HEAP_SCANCACHE * scan_cache, bool is_prepared)
{
  const cubmem::heap_id ref_heap_id =
    cubmem::req_heap_id (thread_p != NULL ? thread_p->private_heap_id : (HL_HEAPID) 0, SHMEM_ID_OOS_BESTSPACE);
  HEAP_OOS_REFERENCE_VECTOR new_refs (ref_heap_id);
  HEAP_OOS_REFERENCE_VECTOR old_refs (ref_heap_id);
  RECDES old_recdes = RECDES_INITIALIZER;
  HEAP_SCANCACHE local_cache;
  bool local_cache_started = false;
  VFID lob_vfid = VFID_INITIALIZER;
  VFID oos_vfid = VFID_INITIALIZER;
  OID class_oid_copy;
  int error_code;
  SCAN_CODE scan_code;

  /* a prepared record's deferred OOS values were never written, so only its stored chains can be intermediates */
  error_code = heap_recdes_get_oos_references (thread_p, new_recdes, new_refs, is_prepared);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /* COPY with a NULL buffer lands the image in the scan cache's area, which the cache owns; so a cache is
   * required, and nothing here frees old_recdes.data. */
  if (scan_cache == NULL)
    {
      if (heap_scancache_quick_start (&local_cache) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      scan_cache = &local_cache;
      local_cache_started = true;
    }

  COPY_OID (&class_oid_copy, class_oid);
  old_recdes.data = NULL;
  scan_code = heap_get_visible_version (thread_p, oid, &class_oid_copy, &old_recdes, scan_cache, COPY, NULL_CHN,
					HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan_code == S_SUCCESS)
    {
      error_code = heap_recdes_get_oos_references (thread_p, &old_recdes, old_refs);
      if (error_code != NO_ERROR)
	{
	  goto end;
	}
    }
  else if (scan_code == S_ERROR)
    {
      /* A real read failure: propagate it rather than silently proceeding with an empty old_refs. */
      ASSERT_ERROR_AND_SET (error_code);
      goto end;
    }
  else
    {
      /* Without the old image, new chains cannot be told from inherited ones, so skip the reclaim: a bounded
       * space leak is safer than deleting a chain the live old version still points at. */
      error_code = NO_ERROR;
      goto end;
    }

  for (size_t i = 0; i < new_refs.size (); i++)
    {
      const HEAP_OOS_REFERENCE *ref = &new_refs[i];
      bool inherited = false;
      bool is_lob = TP_IS_LOB_TYPE (ref->type);

      if (OID_ISNULL (&ref->ref.head_oid))
	{
	  continue;
	}
      for (size_t j = 0; j < old_refs.size (); j++)
	{
	  if (OID_EQ (&ref->ref.head_oid, &old_refs[j].ref.head_oid))
	    {
	      inherited = true;
	      break;
	    }
	}
      if (inherited)
	{
	  continue;
	}

      /* An Internal LOB chain lives in FILE_INTERNAL_LOB; an ordinary OOS (long VARCHAR etc.) chain in FILE_OOS.
       * Both are re-created in the source class when the moved record is built, and both are orphaned once the
       * destination has its own copy, so both intermediates must be dropped. */
      if (is_lob)
	{
	  INTERNAL_LOB_LOCATOR locator = { ref->ref.head_oid, ref->ref.identity_stamp, 0 };

	  if (VFID_ISNULL (&lob_vfid))
	    {
	      if (!heap_oos_find_vfid_by_type (thread_p, hfid, FILE_INTERNAL_LOB, &lob_vfid, false)
		  || VFID_ISNULL (&lob_vfid))
		{
		  /* The class has no LOB file, so it cannot hold a chain this statement made. */
		  continue;
		}
	    }
	  error_code = internal_lob_decode_disk_length (locator, ref->disk_length);
	  if (error_code != NO_ERROR)
	    {
	      goto end;
	    }
	  error_code = internal_lob_delete (thread_p, lob_vfid, locator, true);
	  if (error_code != NO_ERROR)
	    {
	      goto end;
	    }
	}
      else
	{
	  if (VFID_ISNULL (&oos_vfid))
	    {
	      if (!heap_oos_find_vfid_by_type (thread_p, hfid, FILE_OOS, &oos_vfid, false) || VFID_ISNULL (&oos_vfid))
		{
		  /* The class has no OOS file, so it cannot hold a chain this statement made. */
		  continue;
		}
	    }
	  /* at commit, as the LOB branch: a rollback must not re-insert into a slot another chain reused */
	  error_code = oos_log_reclaim_intent (thread_p, oos_vfid, oid_Null_oid, 0, "partition move",
					       cubbase::span < const oos_chain_ref > (&ref->ref, 1));
	  if (error_code != NO_ERROR)
	    {
	      goto end;
	    }
	}
    }

end:
  if (local_cache_started)
    {
      (void) heap_scancache_end (thread_p, &local_cache);
    }
  return error_code;
}

/*
 * locator_update_force () - Update the given object
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap where the object is going to be inserted
 *   class_oid(in):
 *   oid(in): The object identifier
 *   oldrecdes(in):
 *   recdes(in):  The object in disk format
 *   has_index(in): false if we now for sure that there is not any index
 *                   on the instances of the class.
 *   att_id(in): Updated attr id array
 *   n_att_id(in): Updated attr id array length
 *   op_type(in):
 *   scan_cache(in/out): Scan cache used to estimate the best space pages
 *                   between heap changes.
 *   force_count(in):
 *   not_check_fk(in):
 *   repl_inf(in): replication info
 *   pruning_type(in): pruning type
 *   pcontext(in): pruning context
 *   mvcc_reev_data(in): MVCC reevaluation data
 *   force_in_place(in): if UPDATE_INPLACE_NONE then the 'in place' will not be forced
 *			 and the update style will be decided in this function.
 *			 Otherwise the update of the instance will be made in
 *			 place and according to provided style.
 *   need_locking(in): true, if need locking
 *   from_workspace(in): true when recdes is a serialized workspace object (OOS demotion applies before forcing)
 *
 * Note: The given object is updated on this heap and all appropriate
 *              index entries are updated.
 */
static int
locator_update_force (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid, OID * oid, RECDES * oldrecdes,
		      RECDES * recdes, int has_index, ATTR_ID * att_id, int n_att_id, int op_type,
		      HEAP_SCANCACHE * scan_cache, int *force_count, bool not_check_fk, REPL_INFO_TYPE repl_info_type,
		      int pruning_type, PRUNING_CONTEXT * pcontext, MVCC_REEV_DATA * mvcc_reev_data,
		      UPDATE_INPLACE_STYLE force_in_place, LOCATOR_LOCK_POLICY lock_policy, bool from_copyarea,
		      heap_pending_record * pending, bool from_workspace)
{
  /* *INDENT-OFF* */
  std::optional<heap_pending_record> received;
  RECDES converted;
  /* *INDENT-ON* */
  OID rep_dir = { NULL_PAGEID, NULL_SLOTID, NULL_VOLID };
  char *rep_dir_offset;
  char *classname = NULL;	/* Classname to update */
  char *old_classname = NULL;	/* Classname that may have been renamed */

  bool isold_object;		/* Make sure that this is an old object */
  RECDES copy_recdes = RECDES_INITIALIZER;
  SCAN_CODE scan = S_SUCCESS;

  RECDES new_record;
  bool is_cached = false;
  LC_COPYAREA *cache_attr_copyarea = NULL;
  int error_code = NO_ERROR;
  HEAP_SCANCACHE *local_scan_cache;
  bool no_data_new_address = false;
  REPL_INFO repl_info;
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
  RECDES moved_recdes;
  LC_COPYAREA *moved_area = NULL;
  int repl_record_count = -1;

  OID superclass_oid;

  assert (class_oid != NULL && !OID_ISNULL (class_oid));

  OID_SET_NULL (&superclass_oid);

  /*
   * While scanning objects, the given scancache does not fix the last
   * accessed page. So, the object must be copied to the record descriptor.
   */
  copy_recdes.data = NULL;

  *force_count = 0;

  repl_info.repl_info_type = repl_info_type;
  repl_info.need_replication = true;
  repl_info.info = NULL;

  /* the replication records this update logs follow; if it fails, an update record still without its target LSA
   * and the OOS items that follow it are dropped (see the error label), the rest is rolled back with the statement */
  if (!LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true)
    {
      repl_record_count = repl_get_record_count (thread_p);
    }

  if (OID_IS_ROOTOID (class_oid))
    {
      HEAP_OPERATION_CONTEXT update_context;

      if (!OID_IS_ROOTOID (oid))
	{
	  /* Prevent any update on a TDE-encryted class if TDE is not loaded */
	  or_class_tde_algorithm (recdes, &tde_algo);
	  if (tde_algo != TDE_ALGORITHM_NONE && !tde_is_loaded ())
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_CIPHER_IS_NOT_LOADED, 0);
	      error_code = ER_TDE_CIPHER_IS_NOT_LOADED;
	      goto error;
	    }
	}

      /*
       * A CLASS: classes do not have any indices...however, the classname
       * to oid table may need to be updated
       */
      classname = or_class_name (recdes);
      assert (classname != NULL);
      assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

      if (heap_get_class_name_alloc_if_diff (thread_p, oid, classname, &old_classname) != NO_ERROR)
	{
	  /* it is unexpected to fail to get the classname of an existing class */
	  ASSERT_ERROR_AND_SET (error_code);
	  goto error;
	}

      /*
       * Compare the classname pointers. If the same pointers classes are the
       * same since the class was no malloc
       */
      if (old_classname != NULL && old_classname != classname)
	{
	  assert (old_classname != NULL);
	  assert (strlen (old_classname) < DB_MAX_IDENTIFIER_LENGTH);

	  /* Different names, the class was renamed. */
	  error_code = log_add_to_modified_class_list (thread_p, old_classname, oid);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	}

      if ((catcls_Enable == true) && (old_classname != NULL))
	{
	  error_code = catcls_update_catalog_classes (thread_p, old_classname, recdes, oid, force_in_place);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	}

      /* TODO - defence code to save oid of the representation directory */
      if (!OID_IS_ROOTOID (oid))
	{
	  or_class_rep_dir (recdes, &rep_dir);

	  if (OID_ISNULL (&rep_dir))
	    {
	      OID old_rep_dir = { NULL_PAGEID, NULL_SLOTID, NULL_VOLID };
	      RECDES old_record, *old_recdes;

	      old_record.data = NULL;
	      old_recdes = &old_record;

	      if (heap_get_class_record (thread_p, oid, old_recdes, scan_cache, PEEK) == S_SUCCESS)
		{
		  or_class_rep_dir (old_recdes, &old_rep_dir);

		  /* save current oid of the representation directory */
		  if (!OID_ISNULL (&old_rep_dir))
		    {
		      assert (false);	/* should avoid */

		      rep_dir_offset =
			(char *) recdes->data + OR_FIXED_ATTRIBUTES_OFFSET (recdes->data, ORC_CLASS_VAR_ATT_COUNT)
			+ ORC_REP_DIR_OFFSET;

		      OR_PUT_OID (rep_dir_offset, &old_rep_dir);
		    }
		}
	      else
		{
		  /* ignore if the class hasn't been flushed yet */
		  if (er_errid () == ER_HEAP_NODATA_NEWADDRESS)
		    {
		      er_clear ();	/* clear ER_HEAP_NODATA_NEWADDRESS */
		    }
		}
	    }
	}

      heap_create_update_context (&update_context, hfid, oid, class_oid, recdes, scan_cache,
				  UPDATE_INPLACE_CURRENT_MVCCID);
      error_code = heap_update_logical (thread_p, &update_context);
      if (error_code != NO_ERROR)
	{
	  /*
	   * Problems updating the object...Maybe, the transaction should be
	   * aborted by the caller...Quit..
	   */
	  if (error_code == ER_FAILED)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      /* FIXME: better to make functions to return ER_INTERRUPTED rather than ER_FAILED for the case */
	      assert (error_code == ER_INTERRUPTED || error_code == ER_OUT_OF_VIRTUAL_MEMORY);
	    }
	  else
	    {
	      ASSERT_ERROR ();
	    }

	  goto error;
	}
      isold_object = update_context.is_logical_old;

      if (update_context.is_logical_old)
	{
	  /* Update the catalog and hfid cache as long as it is not the root class */
	  if (!OID_IS_ROOTOID (oid))
	    {
#if !defined(NDEBUG)
	      or_class_rep_dir (recdes, &rep_dir);
	      assert (!OID_ISNULL (&rep_dir));
#endif
	      HFID new_hfid = HFID_INITIALIZER;

	      or_class_hfid (recdes, &new_hfid);

	      /* if the hfid for the class is cached, and it is different from the NEW one, delete the previouse one. The new one is cached when it is accessed for the first time */
	      if (!HFID_IS_NULL (&new_hfid))
		{
		  HFID cached_hfid = HFID_INITIALIZER;
		  bool was_cached = false;
		  error_code = heap_get_hfid_if_cached (thread_p, oid, &cached_hfid, NULL, &was_cached);
		  if (error_code != NO_ERROR)
		    {
		      goto error;
		    }
		  /* Invalidate on a cache miss too: a filler may be mid-fill with the pre-update record, and the
		   * delete's generation bump is what makes it withdraw its publish (see heap_hfid_cache_get). */
		  if (!was_cached || !HFID_EQ (&cached_hfid, &new_hfid))
		    {
		      error_code = heap_delete_hfid_from_cache (thread_p, oid);
		      if (error_code != NO_ERROR)
			{
			  goto error;
			}
		    }
		}

	      error_code = catalog_update (thread_p, recdes, oid);
	      if (error_code < 0)
		{
		  /*
		   * An error occurred during the update of the catalog
		   */
		  goto error;
		}
	    }
	}
      else
	{
	  /*
	   * NEW CLASS
	   */
	  if (!OID_IS_ROOTOID (oid))
	    {
	      HEAP_OPERATION_CONTEXT update_context;
	      or_class_rep_dir (recdes, &rep_dir);
	      assert (OID_ISNULL (&rep_dir));

	      if (catalog_insert (thread_p, recdes, oid, &rep_dir) < 0)
		{
		  /*
		   * There is an error inserting the hash entry or catalog
		   * information. The transaction must be aborted by the caller
		   */
		  error_code = ER_FAILED;
		  goto error;
		}

	      assert (!OID_ISNULL (&rep_dir));

	      /* save oid of the representation directory */
	      rep_dir_offset =
		(char *) recdes->data + OR_FIXED_ATTRIBUTES_OFFSET (recdes->data, ORC_CLASS_VAR_ATT_COUNT)
		+ ORC_REP_DIR_OFFSET;

	      OR_PUT_OID (rep_dir_offset, &rep_dir);

	      heap_create_update_context (&update_context, hfid, oid, class_oid, recdes, scan_cache,
					  UPDATE_INPLACE_CURRENT_MVCCID);
	      error_code = heap_update_logical (thread_p, &update_context);
	      if (error_code != NO_ERROR)
		{
		  /*
		   * Problems updating the object...Maybe, the transaction should be
		   * aborted by the caller...Quit..
		   */
		  if (error_code == ER_FAILED)
		    {
		      ASSERT_ERROR_AND_SET (error_code);
		    }
		  else
		    {
		      ASSERT_ERROR ();
		    }
		  goto error;
		}
	      isold_object = update_context.is_logical_old;

#if !defined(NDEBUG)
	      or_class_rep_dir (recdes, &rep_dir);
	      assert (!OID_ISNULL (&rep_dir));
#endif
	    }

	  if (catcls_Enable == true)
	    {
	      error_code = catcls_insert_catalog_classes (thread_p, recdes);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }
	}

      /* system class do not include foreign keys. we need not check here. */

      /* remove XASL cache entries which is relevant with that class */
      if (!OID_IS_ROOTOID (oid))
	{
	  xcache_remove_by_oid (thread_p, oid);
	}

      if (!OID_IS_ROOTOID (oid))
	{
	  fpcache_remove_by_class (thread_p, oid);
	  if (scan_cache != NULL)
	    {
	      scan_cache->reset_oos_prep ();
	    }
	}
    }
  else
    {
      HEAP_OPERATION_CONTEXT update_context;

      local_scan_cache = scan_cache;
      if (pruning_type != DB_NOT_PARTITIONED_CLASS && pcontext != NULL)
	{
	  /* Get a scan_cache object for the actual class which is updated. This object is kept in a list in the
	   * pruning context */
	  OID real_class_oid;
	  HFID real_hfid;
	  PRUNING_SCAN_CACHE *pcache;

	  HFID_COPY (&real_hfid, hfid);
	  COPY_OID (&real_class_oid, class_oid);
	  pcache = locator_get_partition_scancache (pcontext, &real_class_oid, &real_hfid, op_type, false);
	  if (pcache == NULL)
	    {
	      return ER_FAILED;
	    }
	  local_scan_cache = &pcache->scan_cache;
	}

      /* There will be no pruning after this point so we should reset op_type to a non pruning operation */

      if (!mvcc_is_mvcc_disabled_class (class_oid))
	{
	  if (oldrecdes == NULL)
	    {
	      copy_recdes.data = NULL;
	      if (mvcc_reev_data != NULL && mvcc_reev_data->type == REEV_DATA_UPDDEL)
		{
		  /* The new recdes can be changed during reevaluation. That's because new recdes fields may refer
		   * fields of old recdes */
		  mvcc_reev_data->upddel_reev_data->new_recdes = recdes;
		}

	      if (!LOCATOR_LOCKED_AT_SELECT (lock_policy))
		{
		  scan = locator_lock_and_get_object_with_evaluation (thread_p, oid, class_oid, &copy_recdes,
								      local_scan_cache, COPY, NULL_CHN, mvcc_reev_data,
								      LOG_ERROR_IF_DELETED,
								      LOCATOR_LOCK_IS_TRANSIENT (lock_policy), true,
								      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		}
	      else
		{
		  /* old record is read via the MVCC header and the attribute layer only (CBRD-26847) */
		  scan =
		    heap_get_visible_version (thread_p, oid, class_oid, &copy_recdes, local_scan_cache, COPY, NULL_CHN,
					      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		}


	      if (scan == S_SUCCESS && mvcc_reev_data != NULL && mvcc_reev_data->filter_result == V_FALSE)
		{
		  return ER_MVCC_NOT_SATISFIED_REEVALUATION;
		}
	      else if (scan != S_SUCCESS)
		{
		  if (er_errid () == ER_HEAP_NODATA_NEWADDRESS)
		    {
		      force_in_place = UPDATE_INPLACE_CURRENT_MVCCID;

		      /* The object is a new instance, that is only the address (no content) is known by the heap
		       * manager. This is a normal behavior and, if we have an index, we need to add the object to the
		       * index later. Because the following processing can remove this error, we save it here in
		       * no_data_new_address */
		      no_data_new_address = true;
		      er_clear ();	/* clear ER_HEAP_NODATA_NEWADDRESS */
		    }
		  else
		    {
		      if ((scan == S_DOESNT_EXIST || scan == S_SNAPSHOT_NOT_SATISFIED)
			  && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, oid->volid, oid->pageid,
				  oid->slotid);
			}
		      error_code = er_errid ();
		      if (error_code == ER_HEAP_UNKNOWN_OBJECT)
			{
			  er_log_debug (ARG_FILE_LINE, "locator_update_force: unknown oid ( %d|%d|%d )\n",
					oid->pageid, oid->slotid, oid->volid);
			}
		      else if (error_code == NO_ERROR)
			{
			  error_code = ER_FAILED;
			}

		      goto error;
		    }
		}
	      else
		{
		  oldrecdes = &copy_recdes;
		}
	    }

#if defined (SERVER_MODE) && !defined (NDEBUG)
	  if (!HEAP_IS_UPDATE_INPLACE (force_in_place) && !(has_index & LC_FLAG_HAS_UNIQUE_INDEX))
	    {
	      MVCC_REC_HEADER old_rec_header;
	      OID row_class_oid = *class_oid;

	      /* class_oid may be the root of a partitioned table, while the row is locked in its partition */
	      if (pruning_type != DB_NOT_PARTITIONED_CLASS
		  && heap_get_class_oid (thread_p, oid, &row_class_oid) != S_SUCCESS)
		{
		  ASSERT_ERROR_AND_SET (error_code);
		  goto error;
		}

	      or_mvcc_get_header (oldrecdes, &old_rec_header);
	      /* If not inserted by me, I must have lock. */
	      assert (logtb_find_current_mvccid (thread_p) == old_rec_header.mvcc_ins_id
		      || lock_has_lock_on_object (oid, &row_class_oid, X_LOCK) > 0);
	    }
#endif /* SERVER_MODE && !NDEBUG */
	  if (force_in_place == UPDATE_INPLACE_OLD_MVCCID)
	    {
	      MVCC_REC_HEADER old_rec_header, new_rec_header;

	      if (or_mvcc_get_header (oldrecdes, &old_rec_header) != NO_ERROR
		  || or_mvcc_get_header (recdes, &new_rec_header) != NO_ERROR)
		{
		  goto error;
		}

	      if (MVCC_IS_FLAG_SET (&old_rec_header, OR_MVCC_FLAG_VALID_INSID))
		{
		  MVCC_SET_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_INSID);
		  MVCC_SET_INSID (&new_rec_header, MVCC_GET_INSID (&old_rec_header));
		}
	      else
		{
		  MVCC_CLEAR_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_INSID);
		}

	      if (MVCC_IS_HEADER_DELID_VALID (&old_rec_header))
		{
		  MVCC_SET_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_DELID);
		  MVCC_SET_DELID (&new_rec_header, MVCC_GET_DELID (&old_rec_header));
		}
	      else
		{
		  MVCC_CLEAR_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_DELID);
		}

	      if (MVCC_IS_FLAG_SET (&old_rec_header, OR_MVCC_FLAG_VALID_PREV_VERSION))
		{
		  MVCC_SET_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_PREV_VERSION);
		  MVCC_SET_PREVIOUS_VERSION_LSA (&new_rec_header, &MVCC_GET_PREV_VERSION_LSA (&old_rec_header));
		}
	      else
		{
		  MVCC_CLEAR_FLAG_BITS (&new_rec_header, OR_MVCC_FLAG_VALID_PREV_VERSION);
		}

	      if (or_mvcc_set_header (recdes, &new_rec_header) != NO_ERROR)
		{
		  goto error;
		}
	    }
	}
      else
	{
	  if (!HEAP_IS_UPDATE_INPLACE (force_in_place))
	    {
	      force_in_place = UPDATE_INPLACE_CURRENT_MVCCID;
	    }

	  if (lock_object (thread_p, oid, class_oid, X_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      goto error;
	    }

	  if (has_index && oldrecdes == NULL)
	    {
	      /* get the old record first */
	      local_scan_cache->mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
	      if (local_scan_cache->mvcc_snapshot == NULL)
		{
		  error_code = er_errid ();
		  if (error_code == NO_ERROR)
		    {
		      error_code = ER_FAILED;
		    }
		  goto error;
		}

	      /* old record is read only through the attribute layer for index maintenance (CBRD-26847) */
	      scan =
		heap_get_visible_version (thread_p, oid, class_oid, &copy_recdes, local_scan_cache, COPY, NULL_CHN,
					  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	      if (scan == S_SUCCESS)
		{
		  oldrecdes = &copy_recdes;
		}
	      else if (er_errid () == ER_HEAP_NODATA_NEWADDRESS)
		{
		  er_clear ();	/* clear ER_HEAP_NODATA_NEWADDRESS */

		  /* The object is a new instance, that is only the address (no content) is known by the heap manager.
		   * This is a normal behaviour and, if we have an index, we need to add the object to the index later.
		   * Because the following processing can remove this error, we save it here in no_data_new_address */
		  no_data_new_address = true;
		}
	      else
		{
		  error_code = er_errid ();
		  if (error_code == ER_HEAP_UNKNOWN_OBJECT)
		    {
		      er_log_debug (ARG_FILE_LINE, "locator_update_force: unknown oid ( %d|%d|%d )\n", oid->pageid,
				    oid->slotid, oid->volid);
		    }
		  else if (error_code == ER_INTERRUPTED || error_code == ER_OUT_OF_VIRTUAL_MEMORY)
		    {
		      // expected error
		    }
		  else
		    {
		      // todo - why do we force error code?
		      error_code = ER_HEAP_UNKNOWN_OBJECT;
		    }
		  goto error;
		}
	    }
	}

      if (pruning_type != DB_NOT_PARTITIONED_CLASS)
	{
	  OID real_class_oid;
	  HFID real_hfid;
	  int granted;

	  HFID_COPY (&real_hfid, hfid);
	  COPY_OID (&real_class_oid, class_oid);
	  error_code =
	    partition_prune_update (thread_p, class_oid, recdes, pcontext, pruning_type, &real_class_oid, &real_hfid,
				    &superclass_oid, pending);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  /* make sure we use the correct class oid - we could be dealing with a classoid resulted from a unique btid
	   * pruning */
	  if (heap_get_class_oid (thread_p, oid, class_oid) != S_SUCCESS)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      goto error;
	    }

	  error_code = heap_get_class_hfid (thread_p, class_oid, hfid, NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  if (!OID_EQ (class_oid, &real_class_oid))
	    {
	      /* If we have to move the record to another partition, we have to lock the target partition for insert.
	       * The class from which we delete was already locked (X_LOCK for heap scan or IX_LOCK for index scan)
	       * during the SELECT phase of UPDATE */
	      granted = lock_subclass (thread_p, &real_class_oid, &superclass_oid, IX_LOCK, LK_UNCOND_LOCK);
	      if (granted != LK_GRANTED)
		{
		  assert (er_errid () != NO_ERROR);
		  error_code = er_errid ();
		  if (error_code == NO_ERROR)
		    {
		      error_code = ER_FAILED;
		    }
		  goto error;
		}

	      /* The stubs of the row's version name chains of the source partition's OOS file, so the move must not
	       * keep them: finalization keeps a stub only when the destination is the class it was recorded for. */
	      assert (pending == nullptr || !pending->reuses_stubs_of (real_class_oid));

	      /* An Internal LOB chain must live in the LOB file of the row's own heap (reclaim resolves it from
	       * there), so re-create the chains in the partition the row is moving into. */
	      error_code =
		locator_resolve_internal_lob_dml_slots (thread_p, &real_class_oid, oid, recdes, false, from_workspace,
							&moved_recdes, &moved_area, pending);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}

	      if (moved_area != NULL)
		{
		  /* The chains this statement built in the LOB file of class_oid, the partition the row leaves, now
		   * have copies in the destination; drop them, as no row can lead vacuum to them. */
		  error_code = locator_delete_moved_internal_lob_intermediates (thread_p, class_oid, hfid, oid, recdes,
										local_scan_cache, pending != NULL);
		  if (error_code != NO_ERROR)
		    {
		      locator_free_copy_area (moved_area);
		      moved_area = NULL;
		      goto error;
		    }
		}

	      /* a rebuilt record already holds all its chains in the destination: its insert only validates it */
	      error_code =
		locator_move_record (thread_p, hfid, class_oid, oid, &real_class_oid, &real_hfid,
				     moved_area != NULL ? &moved_recdes : recdes, scan_cache, op_type, has_index,
				     force_count, pcontext, mvcc_reev_data, lock_policy,
				     moved_area != NULL ? false : from_copyarea, moved_area != NULL ? NULL : pending,
				     moved_area != NULL ? false : from_workspace);
	      if (moved_area != NULL)
		{
		  locator_free_copy_area (moved_area);
		  moved_area = NULL;
		}
	      if (error_code == NO_ERROR)
		{
		  COPY_OID (class_oid, &real_class_oid);
		  HFID_COPY (hfid, &real_hfid);
		}
	      return error_code;
	    }
	}

      /* Server-side UPDATE already owns its prepared record. Only received inputs
       * can need a second owner for conversion; keep it alive through heap/index writes. */
      /* *INDENT-OFF* */
      if (from_copyarea || from_workspace)
        {
          received.emplace (thread_p);
        }
      error_code = locator_finalize_oos_record (thread_p, class_oid, &recdes, from_copyarea, from_workspace,
                                               pending, received ? &*received : nullptr, &converted,
                                               local_scan_cache);
      /* *INDENT-ON* */
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      /* Update the heap before the indexes and the foreign key check, as locator_insert_force () does: a parent
       * DELETE's wait-out finds this writer only by its heap header. */
      heap_create_update_context (&update_context, hfid, oid, class_oid, recdes, local_scan_cache, force_in_place);
      error_code = heap_update_logical (thread_p, &update_context);
      if (error_code != NO_ERROR)
	{
	  /*
	   * Problems updating the object...Maybe, the transaction should be aborted by the caller...Quit..
	   */
	  if (error_code == ER_FAILED)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      assert (error_code == ER_INTERRUPTED || error_code == ER_OUT_OF_VIRTUAL_MEMORY);
	    }
	  else
	    {
	      ASSERT_ERROR ();
	    }
	  goto error;
	}
      isold_object = update_context.is_logical_old;

      /* AN INSTANCE: Update indices if any */
      if (has_index)
	{
	  if (scan == S_SUCCESS)
	    {
	      error_code =
		locator_update_index (thread_p, recdes, oldrecdes, att_id, n_att_id, oid, class_oid, op_type,
				      local_scan_cache, &repl_info);
	      if (error_code != NO_ERROR)
		{
		  /*
		   * There is an error updating the index... Quit... The
		   * transaction must be aborted by the caller
		   */
		  ASSERT_ERROR ();
		  goto error;
		}
	    }
	  else
	    {
	      /*
	       * We could not get the object.
	       * The object may be a new instance, that is only the address
	       * (no content) is known by the heap manager.
	       */

	      if (no_data_new_address)
		{
		  er_clear ();	/* clear the error code */
		  if (op_type == SINGLE_ROW_MODIFY)
		    {		/* to enable uniqueness checking */
		      op_type = SINGLE_ROW_INSERT;
		    }

		  error_code =
		    locator_add_or_remove_index (thread_p, recdes, oid, class_oid, true, op_type, local_scan_cache,
						 true, true, hfid, NULL, false);
		  if (error_code != NO_ERROR)
		    {
		      ASSERT_ERROR ();
		      goto error;
		    }

		  /* the row had no entry to keep: check every foreign key */
		  att_id = NULL;
		  n_att_id = 0;
		}
	    }

	  /* check the foreign key constraints, after the index update above (see locator_insert_force ()) */
	  if (!not_check_fk && !locator_Dont_check_foreign_key)
	    {
	      error_code =
		locator_check_foreign_key (thread_p, hfid, class_oid, oid, recdes, &new_record, &is_cached,
					   &cache_attr_copyarea, att_id, n_att_id);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}

	      if (is_cached)
		{
		  recdes = &new_record;
		}
	    }
	}

      /*
       * for replication,
       * We have to set UPDATE LSA number to the log info.
       * The target log info was already created when the locator_update_index
       */
      if (!LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true
	  && repl_info.need_replication == true)
	{
	  repl_add_update_lsa (thread_p, oid);
	}

#if defined(ENABLE_UNUSED_FUNCTION)
      if (isold_object == false)
	{
	  locator_increase_catalog_count (thread_p, class_oid);
	}
#endif

      /* remove query result cache entries which are relevant with this class */
      if (!QFILE_IS_LIST_CACHE_DISABLED)
	{
	  if (qexec_clear_list_cache_by_class (thread_p, class_oid) != NO_ERROR)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "locator_update_force: qexec_clear_list_cache_by_class failed for class { %d %d %d }\n",
			    class_oid->pageid, class_oid->slotid, class_oid->volid);
	    }
	  if (!OID_ISNULL (&superclass_oid) && !OID_EQ (&superclass_oid, class_oid))
	    {
	      qmgr_add_modified_class (thread_p, &superclass_oid);
	    }
	  qmgr_add_modified_class (thread_p, class_oid);
	}
    }

  *force_count = 1;

error:

  if (*force_count != 1 && repl_record_count >= 0)
    {
      /* The record of the updated row is logged before the foreign key check and gets its target LSA only above, on
       * success. A failed update must not leave it to be written at commit without the LSA. Every exit after the record
       * is logged comes through this label. */
      repl_cancel_unfilled_update (thread_p, repl_record_count);
    }

  if (old_classname != NULL && old_classname != classname)
    {
      shmem_free_and_init (old_classname);
    }

  if (cache_attr_copyarea != NULL)
    {
      locator_free_copy_area (cache_attr_copyarea);
    }

  return error_code;
}

/*
 * locator_class_has_online_index () - is an index of this class being built online?
 *   return: true when at least one index is in OR_ONLINE_INDEX_BUILDING_IN_PROGRESS
 *   thread_p(in): thread entry
 *   class_oid(in): the class
 *   classrep(in): its latest representation if the caller holds one, else NULL
 *
 * Note: an online build's index entry state carries no MVCCID and names no owner, so the row lock is what keeps
 *	 two writers apart there; such a class keeps it to commit.  One answer holds for the whole statement: the
 *	 status changes only under SCH_M, and a DML statement holds IX on the class to commit.  When the class
 *	 representation cannot be read, the answer is to keep the lock.  A caller holding the representation
 *	 spares asking for it again.
 */
static bool
locator_class_has_online_index (THREAD_ENTRY * thread_p, const OID * class_oid, const OR_CLASSREP * classrep)
{
  OR_CLASSREP *own_classrep = NULL;
  const OR_CLASSREP *rep = classrep;
  int idx_in_cache = -1;
  bool found = false;
  int i;

  assert (class_oid != NULL && !OID_ISNULL (class_oid));

  if (rep == NULL)
    {
      own_classrep = heap_classrepr_get (thread_p, class_oid, NULL, NULL_REPRID, &idx_in_cache);
      if (own_classrep == NULL)
	{
	  return true;
	}
      rep = own_classrep;
    }

  for (i = 0; i < rep->n_indexes; i++)
    {
      if (rep->indexes[i].index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
	{
	  found = true;
	  break;
	}
    }

  if (own_classrep != NULL)
    {
      heap_classrepr_free_and_init (own_classrep, &idx_in_cache);
    }

  return found;
}

/*
 * locator_class_has_triggers () - does the class record list a trigger of its own?
 *   return: true when it does, or when the record cannot be read
 *   thread_p(in): thread entry
 *   class_oid(in): the class
 *
 * Note: an empty trigger list is stored as NULL.  A trigger on an attribute is not listed here; it needs no check,
 *	 since it sends every UPDATE of the class to the client, which keeps its locks.
 */
static bool
locator_class_has_triggers (THREAD_ENTRY * thread_p, const OID * class_oid)
{
  HEAP_SCANCACHE scan_cache;
  RECDES recdes = RECDES_INITIALIZER;
  bool has_triggers = true;

  if (heap_scancache_quick_start_root_hfid (thread_p, &scan_cache) != NO_ERROR)
    {
      return true;
    }
  if (heap_get_class_record (thread_p, class_oid, &recdes, &scan_cache, PEEK) == S_SUCCESS)
    {
      has_triggers = !OR_VAR_IS_NULL (recdes.data, ORC_TRIGGERS_INDEX);
    }
  heap_scancache_end (thread_p, &scan_cache);

  return has_triggers;
}

/*
 * locator_class_keeps_oids () - does the class keep the OIDs of its deleted rows from reuse (DONT_REUSE_OID)?
 *   return: true when it does, or when its heap cannot be looked up
 *   thread_p(in): thread entry
 *   class_oid(in): the class
 */
static bool
locator_class_keeps_oids (THREAD_ENTRY * thread_p, const OID * class_oid)
{
  HFID hfid;
  FILE_TYPE ftype;
  bool found = false;

  if (heap_get_class_info (thread_p, class_oid, &hfid, &ftype, &found) != NO_ERROR || !found)
    {
      return true;
    }

  return ftype != FILE_HEAP_REUSE_SLOTS;
}

/*
 * locator_class_keeps_row_locks () - must the class keep its DELETE and UPDATE row locks to commit?
 *   return: true when a row lock of the class cannot end with its statement
 *   thread_p(in): thread entry
 *   class_oid(in): the class
 *   classrep(in): its latest representation if the caller holds one, else NULL
 *
 * Note: four kinds of class keep them.  One MVCC does not apply to leaves no stamp for a later writer to wait on.
 *	 One with an index being built online: see locator_class_has_online_index ().  The other two have rows the
 *	 client changes, and the client locks a row with no owner check, so a row an earlier statement gave back would
 *	 queue its owner behind a writer parked on the owner's MVCCID self-lock.  One with a trigger of its own:
 *	 INSERT ... ON DUPLICATE KEY UPDATE and REPLACE on it run on the client.  One that keeps its OIDs: only such a
 *	 class can be updated through a view or an updatable result set, and both run on the client.
 */
bool
locator_class_keeps_row_locks (THREAD_ENTRY * thread_p, const OID * class_oid, const OR_CLASSREP * classrep)
{
  return (mvcc_is_mvcc_disabled_class (class_oid) || locator_class_has_online_index (thread_p, class_oid, classrep)
	  || locator_class_has_triggers (thread_p, class_oid) || locator_class_keeps_oids (thread_p, class_oid));
}

/*
 * locator_statement_ends_row_locks () - may the running statement's row locks end with it, as far as the statement
 *					 decides?
 *   return: true when they may; the class has its own say, locator_class_keeps_row_locks ()
 *   thread_p(in): thread entry
 *   change(in): what the statement did to the rows
 *
 * Note: an uncommitted change is guarded by its stamp and our MVCCID self-lock, so its row lock may end unless the
 *	 stamp can go before commit in a statement nested in another.  Under a savepoint it may end too: a rollback to
 *	 it sends the writers waiting on the stamp back to read (lock_deferred_wake_mark ()).  At any isolation level:
 *	 a writer settled on the stamp judges it by its own isolation level, not ours, and no level promises the lock
 *	 on a row the scan locked but left unchanged.  Ask with the transient scope open.
 */
bool
locator_statement_ends_row_locks (THREAD_ENTRY * thread_p, STMT_ROW_CHANGE change)
{
  if (change != STMT_ROW_CHANGE_UNCOMMITTED)
    {
      return true;
    }

  return lock_transient_scope_is_outermost (thread_p);
}

/*
 * locator_can_release_row_lock_at_statement_end () - may a row lock the running statement took end with it?
 *   return: true when it may
 *   thread_p(in): thread entry
 *   class_oid(in): class of the row
 *   change(in): what the statement did to the row
 */
bool
locator_can_release_row_lock_at_statement_end (THREAD_ENTRY * thread_p, const OID * class_oid, STMT_ROW_CHANGE change)
{
  return (locator_statement_ends_row_locks (thread_p, change)
	  && (change != STMT_ROW_CHANGE_UNCOMMITTED || !locator_class_keeps_row_locks (thread_p, class_oid, NULL)));
}

/*
 * locator_delete_force () - Delete the given object
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap where the object is going to be inserted
 *   oid(in): The object identifier
 *   has_index(in): false if we now for sure that there is not any index on the instances of the class.
 *   op_type(in):
 *   scan_cache(in/out): Scan cache used to estimate the best space pages between heap changes.
 *   force_count(in):
 *   mvcc_reev_data(in): MVCC data
 *   lock_policy(in): where the row lock is taken and how long it is kept
 *
 * Note: The given object is deleted on this heap and all appropiate index entries are deleted.
 */
int
locator_delete_force (THREAD_ENTRY * thread_p, HFID * hfid, OID * oid, int has_index, int op_type,
		      HEAP_SCANCACHE * scan_cache, int *force_count, MVCC_REEV_DATA * mvcc_reev_data,
		      LOCATOR_LOCK_POLICY lock_policy)
{
  return locator_delete_force_internal (thread_p, hfid, oid, has_index, op_type, scan_cache, force_count,
					mvcc_reev_data, FOR_INSERT_OR_DELETE, NULL, NULL, lock_policy);
}

/*
 * locator_delete_force_for_moving () - Delete the given object
 *                                      To move record between partitions.
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in):
 *   hfid(in): Heap where the object is going to be inserted
 *   oid(in): The object identifier
 *   has_index(in): false if we now for sure that there is not any index on the instances of the class.
 *   op_type(in):
 *   scan_cache(in/out): Scan cache used to estimate the best space pages between heap changes.
 *   force_count(in):
 *   mvcc_reev_data(in): MVCC data
 *   new_obj_oid(in): next version - only to be used with records relocated in other partitions, in MVCC.
 *   partition_oid(in): new partition class oid
 *   lock_policy(in): where the row lock is taken and how long it is kept
 *
 * Note: The given object is deleted on this heap and all appropriate index entries are deleted.
 */
static int
locator_delete_force_for_moving (THREAD_ENTRY * thread_p, HFID * hfid, OID * oid, int has_index, int op_type,
				 HEAP_SCANCACHE * scan_cache, int *force_count, MVCC_REEV_DATA * mvcc_reev_data,
				 OID * new_obj_oid, OID * partition_oid, LOCATOR_LOCK_POLICY lock_policy)
{
  return locator_delete_force_internal (thread_p, hfid, oid, has_index, op_type, scan_cache, force_count,
					mvcc_reev_data, FOR_MOVE, new_obj_oid, partition_oid, lock_policy);
}

/*
 * locator_delete_force_internal () - helper function of locator_delete_force
 *
 *   hfid(in): Heap where the object is going to be inserted
 *   oid(in): The object identifier
 *   has_index(in): false if we now for sure that there is not any index on the instances of the class.
 *   op_type(in):
 *   scan_cache(in/out): Scan cache used to estimate the best space pages between heap changes.
 *   force_count(in):
 *   mvcc_reev_data(in): MVCC data
 *   idx_action_flag(in): is moving record between partitioned table?
 *			  If FOR_MOVE, this delete&insert is caused by
 *			  'UPDATE ... SET ...', NOT 'DELETE FROM ...'
 *   new_obj_oid(in): next version - only to be used with records relocated in other partitions, in MVCC.
 *   partition_oid(in): new partition class oid
 *   lock_policy(in): where the row lock is taken and how long it is kept
 *
 * Note: The given object is deleted on this heap and all appropriate index entries are deleted.
 */
static int
locator_delete_force_internal (THREAD_ENTRY * thread_p, HFID * hfid, OID * oid, int has_index, int op_type,
			       HEAP_SCANCACHE * scan_cache, int *force_count, MVCC_REEV_DATA * mvcc_reev_data,
			       LOCATOR_INDEX_ACTION_FLAG idx_action_flag, OID * new_obj_oid, OID * partition_oid,
			       LOCATOR_LOCK_POLICY lock_policy)
{
  bool isold_object;		/* Make sure that this is an old object during the deletion */
  OID class_oid = { NULL_PAGEID, NULL_SLOTID, NULL_VOLID };
  /* Class identifier */
  char *classname;		/* Classname to update */
  RECDES copy_recdes;
  int error_code = NO_ERROR;
  bool deleted = false;
  SCAN_CODE scan_code = S_SUCCESS;

  /* Update note : While scanning objects, the given scancache does not fix the last accessed page. So, the object must
   * be copied to the record descriptor. Changes : (1) variable name : peek_recdes => copy_recdes (2) function call :
   * heap_get_visible_version(..., PEEK, ...) => heap_get_visible_version(..., COPY, ...) (3) SCAN_CODE scan, char *new_area are added */

  copy_recdes.data = NULL;

  *force_count = 0;

  /*
   * Is the object a class ?
   */
  isold_object = true;

  copy_recdes.data = NULL;

  if (LOCATOR_LOCKED_AT_SELECT (lock_policy))
    {
      /* the reevaluation is not necessary if the object is already locked */
      mvcc_reev_data = NULL;
    }

  if (LOCATOR_LOCKED_AT_SELECT (lock_policy))
    {
      /* The select phase holds the row lock, so do not ask for it again.  Read the last version, not the visible
       * one: the index keys to remove are the last version's. */
      scan_code =
	locator_get_last_version_locked_at_select (thread_p, oid, &class_oid, &copy_recdes, scan_cache,
						   HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
    }
  else
    {
      scan_code =
	locator_lock_and_get_object_with_evaluation (thread_p, oid, &class_oid, &copy_recdes, scan_cache, COPY,
						     NULL_CHN, mvcc_reev_data, LOG_WARNING_IF_DELETED,
						     LOCATOR_LOCK_IS_TRANSIENT (lock_policy), true,
						     HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
    }

  if (scan_code == S_SUCCESS && mvcc_reev_data != NULL && mvcc_reev_data->filter_result == V_FALSE)
    {
      return ER_MVCC_NOT_SATISFIED_REEVALUATION;
    }

  if (scan_code != S_SUCCESS)
    {
      error_code = er_errid ();

      if (error_code == ER_HEAP_NODATA_NEWADDRESS)
	{
	  isold_object = false;
	  er_clear ();		/* clear ER_HEAP_NODATA_NEWADDRESS */

	  error_code = NO_ERROR;
	}
      else if (error_code == ER_HEAP_UNKNOWN_OBJECT || scan_code == S_DOESNT_EXIST)
	{
	  isold_object = false;
	  er_clear ();

	  error_code = NO_ERROR;
	  goto error;
	}
      else
	{
	  /*
	   * Problems reading the object...Maybe, the transaction should be
	   * aborted by the caller...Quit..
	   */
	  if (error_code == NO_ERROR)
	    {
	      error_code = ER_FAILED;
	    }
	  goto error;
	}
    }

  if (isold_object == false)
    {
      OID_SET_NULL (&class_oid);
    }

  if (isold_object == true && OID_IS_ROOTOID (&class_oid))
    {
      /*
       * A CLASS: Remove class from catalog and
       *          remove any indices on that class
       *          remove XASL cache entries which is relevant with that class
       */

      /* Delete the classname entry */
      classname = or_class_name (&copy_recdes);
      assert (classname != NULL);
      assert (strlen (classname) < DB_MAX_IDENTIFIER_LENGTH);

      /* Note: by now, the client has probably already requested this class be deleted. We try again here just to be
       * sure it has been marked properly.  Note that we would normally want to check the return code, but we must not
       * check the return code for this one function in its current form, because we cannot distinguish between a class
       * that has already been marked deleted and a real error. */
      (void) xlocator_delete_class_name (thread_p, classname);
      /* remove from the catalog... when is not the root */
      if (!OID_IS_ROOTOID (oid))
	{
	  error_code = catalog_delete (thread_p, oid);
	  if (error_code != NO_ERROR)
	    {
	      er_log_debug (ARG_FILE_LINE, "locator_delete_force: ct_delete_catalog failed for tran %d\n",
			    LOG_FIND_THREAD_TRAN_INDEX (thread_p));
	      goto error;
	    }
	}
      if (catcls_Enable)
	{
	  error_code = catcls_delete_catalog_classes (thread_p, classname, oid);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	}

      /* remove XASL cache entries which is relevant with that class */
      if (!OID_IS_ROOTOID (oid))
	{
	  xcache_remove_by_oid (thread_p, oid);
	}

      if (!OID_IS_ROOTOID (oid))
	{
	  fpcache_remove_by_class (thread_p, oid);
	  if (scan_cache != NULL)
	    {
	      scan_cache->reset_oos_prep ();
	    }
	}
    }
  else
    {
      /*
       * Likely an INSTANCE: Apply the necessary index deletions
       *
       * If this is a server delete on an instance, the object must be locked
       * in exclusive  mode since it is likely that we have just added an
       * SIX lock on the class at this moment.
       *
       * Note that we cannot have server deletes on classes.
       */
      if (isold_object == true && has_index)
	{
#if defined (SERVER_MODE)
	  /* MVCC keeps the deleted version readable while indexes are updated. In standalone mode,
	   * heap deletion eagerly reclaims OOS values, so defer it until index and partition work finish. */
	  if (!mvcc_is_mvcc_disabled_class (&class_oid))
	    {
	      HEAP_OPERATION_CONTEXT delete_context;

	      /* build operation context */
	      heap_create_delete_context (&delete_context, hfid, oid, &class_oid, scan_cache);

	      /* attempt delete */
	      if (heap_delete_logical (thread_p, &delete_context) != NO_ERROR)
		{
		  /*
		   * Problems deleting the object...Maybe, the transaction should be
		   * aborted by the caller...Quit..
		   */
		  error_code = er_errid ();
		  er_log_debug (ARG_FILE_LINE, "locator_delete_force: hf_delete failed for tran %d\n",
				LOG_FIND_THREAD_TRAN_INDEX (thread_p));
		  if (error_code == NO_ERROR)
		    {
		      error_code = ER_FAILED;
		    }
		  goto error;
		}

	      deleted = true;
	    }
#endif /* SERVER_MODE */

	  if (idx_action_flag == FOR_INSERT_OR_DELETE)
	    {
	      error_code =
		locator_add_or_remove_index (thread_p, &copy_recdes, oid, &class_oid, false, op_type, scan_cache, true,
					     true, hfid, NULL, false);
	    }
	  else
	    {
	      error_code =
		locator_add_or_remove_index_for_moving (thread_p, &copy_recdes, oid, &class_oid, false, op_type,
							scan_cache, true, true, hfid, NULL, false);
	    }

	  if (error_code != NO_ERROR)
	    {
	      /*
	       * There is an error deleting the index... Quit... The
	       * transaction must be aborted by the caller
	       */
	      goto error;
	    }
	}

      /* remove query result cache entries which are relevant with this class */
      if (!QFILE_IS_LIST_CACHE_DISABLED && !OID_ISNULL (&class_oid))
	{
	  OID superclass_oid;
	  OID real_class_oid;
	  HFID real_hfid;

	  if (qexec_clear_list_cache_by_class (thread_p, &class_oid) != NO_ERROR)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "locator_delete_force: qexec_clear_list_cache_by_class failed for class { %d %d %d }\n",
			    class_oid.pageid, class_oid.slotid, class_oid.volid);
	    }

	  OID_SET_NULL (&superclass_oid);

	  HFID_COPY (&real_hfid, hfid);
	  COPY_OID (&real_class_oid, &class_oid);

	  error_code =
	    partition_prune_update (thread_p, &class_oid, &copy_recdes, NULL, DB_PARTITIONED_CLASS, &real_class_oid,
				    &real_hfid, &superclass_oid);

	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  if (!OID_ISNULL (&superclass_oid) && !OID_EQ (&superclass_oid, &class_oid))
	    {
	      qmgr_add_modified_class (thread_p, &superclass_oid);
	    }
	  qmgr_add_modified_class (thread_p, &class_oid);
	}
    }

  if (!deleted)
    {
      HEAP_OPERATION_CONTEXT delete_context;

      /* build operation context */
      heap_create_delete_context (&delete_context, hfid, oid, &class_oid, scan_cache);

      /* attempt delete */
      if (heap_delete_logical (thread_p, &delete_context) != NO_ERROR)
	{
	  /*
	   * Problems deleting the object...Maybe, the transaction should be
	   * aborted by the caller...Quit..
	   */
	  er_log_debug (ARG_FILE_LINE, "locator_delete_force: hf_delete failed for tran %d\n",
			LOG_FIND_THREAD_TRAN_INDEX (thread_p));
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  if (error_code == NO_ERROR)
	    {
	      error_code = ER_FAILED;
	    }
	  goto error;
	}
      deleted = true;
    }
  *force_count = 1;

#if defined(ENABLE_UNUSED_FUNCTION)
  if (isold_object == true && !OID_IS_ROOTOID (&class_oid))
    {
      /* decrease the counter of the catalog */
      locator_decrease_catalog_count (thread_p, &class_oid);
    }
#endif

error:

  return error_code;
}

/*
 * locator_delete_lob_force () - Delete all bfile which is in the given object
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in):
 *   class_oid(in):
 *   oid(in):
 *   recdes(in):
 */
int
locator_delete_lob_force (THREAD_ENTRY * thread_p, OID * class_oid, OID * oid, RECDES * recdes)
{
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_ATTRVALUE *value;
  bool attr_info_inited;
  HEAP_SCANCACHE scan_cache;
  RECDES copy_recdes = RECDES_INITIALIZER;
  bool scan_cache_inited;
  bool found;
  int i;
  int error_code = NO_ERROR;
  int scan_cache_error_code;

  assert ((class_oid != NULL) && (recdes != NULL || oid != NULL));

  attr_info_inited = false;
  scan_cache_inited = false;
  found = false;

  error_code = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  attr_info_inited = true;

  /* check if lobfile attribute exists */
  for (i = 0; i < attr_info.num_values; i++)
    {
      value = &attr_info.values[i];
      if (value->last_attrepr->type == DB_TYPE_BFILE || value->last_attrepr->type == DB_TYPE_CFILE)
	{
	  found = true;
	  break;
	}
    }

  if (found)
    {
      if (recdes == NULL)
	{
	  SCAN_CODE scan;

	  error_code = heap_scancache_quick_start (&scan_cache);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	  scan_cache_inited = true;

	  /* LOB locators are resolved per attribute by heap_attrinfo_delete_lob (CBRD-26847) */
	  scan =
	    heap_get_visible_version (thread_p, oid, class_oid, &copy_recdes, &scan_cache, COPY, NULL_CHN,
				      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (scan != S_SUCCESS)
	    {
	      error_code = er_errid ();
	      if (error_code == NO_ERROR)
		{
		  error_code = ER_FAILED;
		}
	      goto error;
	    }
	  recdes = &copy_recdes;
	}

      error_code = heap_attrinfo_delete_lobfile (thread_p, recdes, &attr_info);
    }

error:

  if (attr_info_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  if (scan_cache_inited)
    {
      scan_cache_error_code = heap_scancache_end (thread_p, &scan_cache);
      if (error_code == NO_ERROR && scan_cache_error_code != NO_ERROR)
	{
	  error_code = scan_cache_error_code;
	}
    }

  return error_code;
}


/*
 * locator_class_has_lob_attribute () - Does this class hold a BLOB/CLOB attribute?
 *   return: NO_ERROR, or the error that prevented the answer
 *   has_lob(out): set only on NO_ERROR
 *
 * A failure must not be reported as "no": the record would then be stored as sent, writing a locator text to disk
 * as the new LOB content.
 */
static int
locator_class_has_lob_attribute (THREAD_ENTRY * thread_p, const OID * class_oid, bool * has_lob_out)
{
  OR_CLASSREP *classrepr;
  int classrepr_cache_index = -1;
  bool has_lob = false;
  int i;

  *has_lob_out = false;

  classrepr = heap_classrepr_get (thread_p, class_oid, NULL, NULL_REPRID, &classrepr_cache_index);
  if (classrepr == NULL)
    {
      /* No representation at all is a legitimate answer for a class that cannot hold a LOB (unit-test
       * fixtures); anything else is a real failure and must reach the caller. */
      return er_errid () != NO_ERROR ? er_errid () : NO_ERROR;
    }

  for (i = 0; i < classrepr->n_attributes && !has_lob; i++)
    {
      has_lob = TP_IS_LOB_TYPE (classrepr->attributes[i].type);
    }

  heap_classrepr_free (classrepr, &classrepr_cache_index);
  *has_lob_out = has_lob;
  return NO_ERROR;
}

/*
 * locator_resolve_internal_lob_dml_slots () - Rebuild a client-created record so Internal LOB DML slot markers are
 *                                             consumed by the active COPY-style stream session.
 *
 * Locator force does not normally pass client records through heap_attrinfo_transform_to_disk (), so a slot
 * marker would otherwise be persisted as ordinary CLOB/BLOB data.
 *
 * from_client: the record came from the client workspace, so a locator it carries was issued to the client and its
 *              class is locked before the chain is cloned; a server-built record's source is locked already.
 *              The BFILE/CFILE files of a client record that is rebuilt are put into the column directories too.
 * pending: owner of a prepared record's deferred OOS values, so they can be read; NULL for a disk record.
 */
static int
locator_resolve_internal_lob_dml_slots (THREAD_ENTRY * thread_p, const OID * class_oid, const OID * inst_oid,
					RECDES * source_recdes, bool is_update, bool from_client,
					RECDES * resolved_recdes, LC_COPYAREA ** resolved_area,
					const heap_pending_record * pending)
{
  HEAP_CACHE_ATTRINFO attr_info;
  bool attr_info_inited = false;
  bool has_dml_slot = false;
  bool has_lob_locator = false;
  bool dml_stream_active;
  int error_code = NO_ERROR;

  assert (class_oid != NULL);
  assert (inst_oid != NULL);
  assert (source_recdes != NULL);
  assert (resolved_recdes != NULL);
  assert (resolved_area != NULL);

  *resolved_recdes = *source_recdes;
  *resolved_area = NULL;

  if (OID_ISNULL (class_oid) || OID_IS_ROOTOID (class_oid) || oid_is_system_class (class_oid))
    {
      /* DDL flushes class objects, whose class is the root class: that one has no representation to read, and
       * neither a class object nor a catalog instance can hold an Internal LOB. */
      return NO_ERROR;
    }

  /* Standalone loaddb raises internal_lob_adopts_locators at its first LOB value and keeps it for the rest of the
   * load, but a class without a LOB attribute holds no adopted locator either: still skip its records here. */
  dml_stream_active = session_has_internal_lob_dml_stream (thread_p);
  if (!dml_stream_active)
    {
      bool class_has_lob = false;

      error_code = locator_class_has_lob_attribute (thread_p, class_oid, &class_has_lob);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      if (!class_has_lob)
	{
	  return NO_ERROR;
	}
    }

  error_code = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  attr_info_inited = true;

  error_code = heap_attrinfo_read_dbvalues (thread_p, inst_oid, source_recdes, &attr_info, pending);
  if (error_code != NO_ERROR)
    {
      goto exit;
    }

  for (int i = 0; i < attr_info.num_values; i++)
    {
      DB_VALUE *value = &attr_info.values[i].dbvalue;
      INTERNAL_LOB_LOCATOR round_tripped_locator;
      int original_marker;

      if (!TP_IS_LOB_TYPE (DB_VALUE_DOMAIN_TYPE (value)) || DB_IS_NULL (value))
	{
	  continue;
	}

      original_marker = db_value_get_internal_lob_marker (value);
      if (dml_stream_active)
	{
	  if (original_marker != DB_VALUE_INTERNAL_LOB_MARKER_DML_SLOT)
	    {
	      /* Workspace object memory keeps only a locator's marker, so a slot marker is lost before the record is
	       * serialized. Only while the owning stream is active, restore the reserved envelope marker and require
	       * the full slot syntax. consume_lob_slot() performs the authoritative slot/type check. */
	      db_value_mark_internal_lob (value, DB_VALUE_INTERNAL_LOB_MARKER_DML_SLOT);
	    }

	  if (internal_lob_db_value_is_dml_slot (value, NULL))
	    {
	      has_dml_slot = true;
	      continue;
	    }
	}

      /* Standalone loaddb owns the storage already and assigns an adopted locator, which loses its marker the
       * same way. Restore it only while that loader declared itself, and only for the adopted form: a bare
       * locator would mean cloning storage the record did not create. */
      if (thread_p->internal_lob_adopts_locators)
	{
	  INTERNAL_LOB_LOCATOR adopted_locator;

	  db_value_mark_internal_lob (value, DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR);
	  if (internal_lob_db_value_is_locator (value, &adopted_locator) && adopted_locator.adopted)
	    {
	      has_dml_slot = true;
	      continue;
	    }
	}

      /* Only a marked value is a locator: a client marks the ones it was issued, a stub read from disk comes marked.
       * An unmarked string is content, whatever it reads. */
      if (original_marker != DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR)
	{
	  db_value_mark_internal_lob (value, original_marker);
	  continue;
	}
      db_value_mark_internal_lob (value, DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR);
      /* An adopted locator is refused, as the XASL path does, rather than sharing a chain it does not own. */
      if (internal_lob_db_value_is_locator (value, &round_tripped_locator))
	{
	  if (round_tripped_locator.adopted)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED, 0);
	      error_code = ER_INTERNAL_LOB_LOCATOR_NOT_AUTHORIZED;
	      goto exit;
	    }
	  /* the clone reads the source chain, so keep its class from being dropped meanwhile */
	  if (from_client)
	    {
	      error_code = internal_lob_lock_locator_class (thread_p, round_tripped_locator);
	      if (error_code != NO_ERROR)
		{
		  goto exit;
		}
	    }
	  has_lob_locator = true;
	  continue;
	}
      db_value_mark_internal_lob (value, original_marker);
    }

  if (!has_dml_slot && !has_lob_locator)
    {
      goto exit;
    }

  if (from_client && !LOG_CHECK_LOG_APPLIER (thread_p))
    {
      /* the caller does not pass the rebuilt record as a workspace record, so locator_finalize_oos_record () does not
       * put its BFILE/CFILE files into the column directories (CBRD-27892): do it here */
      bool relocated;

      error_code = heap_relocate_workspace_lob_values (thread_p, class_oid, &attr_info, &relocated);
      if (error_code != NO_ERROR)
	{
	  goto exit;
	}
    }

  /* the rebuilt record publishes its own chains, as heap_attrinfo_prepare_record () does */
  if (heap_oos_begin_insert_publication (thread_p) != S_SUCCESS)
    {
      error_code = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto exit;
    }
  *resolved_area =
    locator_allocate_copy_area_by_attr_info (thread_p, &attr_info, is_update ? source_recdes : NULL,
					     resolved_recdes, source_recdes->length + OR_MVCC_MAX_HEADER_SIZE,
					     LOB_FLAG_INCLUDE_LOBFILE);
  if (*resolved_area == NULL)
    {
      error_code = er_errid ();
      if (error_code == NO_ERROR)
	{
	  error_code = ER_FAILED;
	}
    }

exit:
  if (attr_info_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  return error_code;
}

/*
 * locator_force_for_multi_update () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   force_area(in):  Copy area where objects are placed
 *
 * Note: This function update given objects that are sent by clients.
 *              The objects are updated by multiple row update performed
 *              on client and sent to the server through flush request.
 */
static int
locator_force_for_multi_update (THREAD_ENTRY * thread_p, LC_COPYAREA * force_area)
{
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for object */
  HEAP_SCANCACHE scan_cache;
  int scan_cache_inited = 0;
  LOG_TDES *tdes;
  int i;
  int force_count;
  int tran_index;
  int error_code = NO_ERROR;
  REPL_INFO_TYPE repl_info;
  int has_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      error_code = ER_LOG_UNKNOWN_TRANINDEX;
      goto error;
    }

  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (force_area);

  if (locator_manyobj_flag_is_set (mobjs, START_MULTI_UPDATE))
    {
      assert (tdes->m_multiupd_stats.empty ());
    }

  if (mobjs->num_objs > 0)
    {
      int first_update_obj = -1, last_update_obj = -1;

      /*
       * Find first and last UPDATE objects
       */
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
      obj = LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj);
      for (i = 0; i < mobjs->num_objs; i++)
	{
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	  if (LC_IS_FLUSH_UPDATE (obj->operation))
	    {
	      last_update_obj = i;
	      if (first_update_obj == -1)
		{
		  first_update_obj = i;
		}
	    }
	}
      if (last_update_obj == -1)
	{
	  /* this is not exactly an error case, but we somehow managed to generate a multi-update flush with no updated
	   * objects */
	  error_code = NO_ERROR;
	  goto error;
	}

      /*
       * Flush objects
       */
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
      obj = LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj);
      LC_RECDES_IN_COPYAREA (force_area, &recdes);

      for (i = 0; i < mobjs->num_objs; i++)
	{
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	  LC_RECDES_TO_GET_ONEOBJ (force_area, obj, &recdes);

	  /* skip all non-updates operations and updates of class objects (non-updates operations and class objects are
	   * already flushed in xlocator_force) */
	  if (!LC_IS_FLUSH_UPDATE (obj->operation) || OID_EQ (&obj->class_oid, oid_Root_class_oid))
	    {
	      continue;
	    }

	  if (!scan_cache_inited)
	    {
	      /* Initialize a modify scancache */
	      error_code =
		locator_start_force_scan_cache (thread_p, &scan_cache, &obj->hfid, &obj->class_oid, MULTI_ROW_UPDATE);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	      scan_cache_inited = 1;
	    }

	  if (locator_manyobj_flag_is_set (mobjs, START_MULTI_UPDATE) && i == first_update_obj)
	    {
	      repl_info = REPL_INFO_TYPE_RBR_START;
	    }
	  else if (locator_manyobj_flag_is_set (mobjs, END_MULTI_UPDATE) && i == last_update_obj)
	    {
	      repl_info = REPL_INFO_TYPE_RBR_END;
	    }
	  else
	    {
	      repl_info = REPL_INFO_TYPE_RBR_NORMAL;
	    }
	  has_index = LC_ONEOBJ_GET_INDEX_FLAG (obj);
	  /* the supplemental log of each row tells whether a trigger made its change, as for a single row */
	  thread_p->trigger_involved = LC_ONEOBJ_IS_TRIGGER_INVOLVED (obj);

	  scan_cache.mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
	  if (scan_cache.mvcc_snapshot == NULL)
	    {
	      error_code = er_errid ();
	      if (error_code == NO_ERROR)
		{
		  error_code = ER_FAILED;
		}

	      goto error;
	    }

	  RECDES resolved_recdes;
	  LC_COPYAREA *resolved_area = NULL;
	  error_code =
	    locator_resolve_internal_lob_dml_slots (thread_p, &obj->class_oid, &obj->oid, &recdes, true, true,
						    &resolved_recdes, &resolved_area);
	  if (error_code != NO_ERROR)
	    {
	      if (resolved_area != NULL)
		{
		  locator_free_copy_area (resolved_area);
		}
	      goto error;
	    }

	  /* a record rebuilt by the resolve step already holds its chains: finalize only validates it */
	  error_code = locator_update_force (thread_p, &obj->hfid, &obj->class_oid, &obj->oid, NULL,
					     &resolved_recdes, has_index, NULL, 0, MULTI_ROW_UPDATE, &scan_cache,
					     &force_count, false, repl_info, DB_NOT_PARTITIONED_CLASS, NULL,
					     NULL, UPDATE_INPLACE_NONE, LOCATOR_LOCK_AT_FORCE, resolved_area == NULL,
					     NULL, resolved_area == NULL);
	  if (resolved_area != NULL)
	    {
	      locator_free_copy_area (resolved_area);
	    }
	  if (error_code != NO_ERROR)
	    {
	      (void) heap_oos_begin_insert_publication (thread_p);
	    }
	  if (error_code != NO_ERROR)
	    {
	      /*
	       * Problems updating the object...Maybe, the transaction should be
	       * aborted by the caller...Quit..
	       */
	      goto error;
	    }
	}			/* end-for */
      thread_p->trigger_involved = false;

      if (scan_cache.m_index_stats != NULL)
	{
	  tdes->m_multiupd_stats += *scan_cache.m_index_stats;
	}
      locator_end_force_scan_cache (thread_p, &scan_cache);
      scan_cache_inited = 0;
    }

  if (locator_manyobj_flag_is_set (mobjs, END_MULTI_UPDATE))
    {
      // *INDENT-OFF*
      for (const auto & it:tdes->m_multiupd_stats.get_map ())
	{
	  if (!it.second.is_unique ())
	    {
	      BTREE_SET_UNIQUE_VIOLATION_ERROR (thread_p, NULL, NULL, &mobjs->objs.class_oid, &it.first, NULL);
	      error_code = ER_BTREE_UNIQUE_FAILED;
	      goto error;
	    }
	  error_code = logtb_tran_update_unique_stats (thread_p, it.first, it.second, true);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto error;
	    }
	}
      // *INDENT-ON*
      tdes->m_multiupd_stats.clear ();
    }

  return error_code;

error:
  thread_p->trigger_involved = false;

  if (scan_cache_inited)
    {
      locator_end_force_scan_cache (thread_p, &scan_cache);
    }

  if (tdes != NULL)
    {
      tdes->m_multiupd_stats.clear ();
    }

  return error_code;
}

/*
 * locator_repl_add_error_to_copyarea () - place error info into copy area that
 *                                         will be sent to client
 *
 * return:
 *
 *   copy_area(out): copy area where error info will be placed
 *   recdes(in): struct that describes copy_area
 *   obj(in): object that describes the operation which caused an error
 *   key_value(in): primary key value
 *   err_code(in):
 *   err_msg(in):
 */
static void
locator_repl_add_error_to_copyarea (LC_COPYAREA ** copy_area, RECDES * recdes, LC_COPYAREA_ONEOBJ * obj,
				    DB_VALUE * key_value, int err_code, const char *err_msg)
{
  LC_COPYAREA *new_copy_area = NULL;
  LC_COPYAREA_MANYOBJS *reply_mobjs = NULL;
  LC_COPYAREA_ONEOBJ *reply_obj = NULL;
  char *ptr;
  int packed_length = 0, round_length;
  int prev_offset, prev_length;

  packed_length += OR_VALUE_ALIGNED_SIZE (key_value);
  packed_length += OR_INT_SIZE;
  packed_length += or_packed_string_length (err_msg, NULL);

  if (packed_length > recdes->area_size)
    {
      int new_length, nw_pagesize;

      prev_offset = CAST_BUFLEN (recdes->data - (*copy_area)->mem);
      prev_length = (*copy_area)->length;

      nw_pagesize = db_network_page_size ();
      new_length = prev_length + CEIL_PTVDIV (packed_length - recdes->area_size, nw_pagesize) * nw_pagesize;

      new_copy_area = locator_reallocate_copy_area_by_length (*copy_area, new_length);
      if (new_copy_area == NULL)
	{
	  /* failed to reallocate copy area. skip the current error */
	  return;
	}
      else
	{
	  recdes->data = new_copy_area->mem + prev_offset;
	  recdes->area_size += CAST_BUFLEN (new_copy_area->length - prev_length);
	  *copy_area = new_copy_area;
	}
    }

  reply_mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (*copy_area);
  reply_obj = LC_FIND_ONEOBJ_PTR_IN_COPYAREA (reply_mobjs, reply_mobjs->num_objs);

  ptr = recdes->data;
  ptr = or_pack_mem_value (ptr, key_value, NULL);
  if (ptr == NULL)
    {
      /* failed to pack the key value. skip the current error */
      return;
    }
  ptr = or_pack_int (ptr, err_code);
  ptr = or_pack_string (ptr, err_msg);

  reply_obj->length = CAST_BUFLEN (ptr - recdes->data);
  reply_obj->offset = CAST_BUFLEN (recdes->data - (*copy_area)->mem);
  COPY_OID (&reply_obj->class_oid, &obj->class_oid);
  reply_obj->operation = obj->operation;

  reply_mobjs->num_objs++;

  recdes->length = reply_obj->length;
  round_length = DB_ALIGN (recdes->length, MAX_ALIGNMENT);
#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (recdes->data + recdes->length, 0, MIN (round_length - recdes->length, recdes->area_size - recdes->length));
#endif
  recdes->data += round_length;
  recdes->area_size -= round_length + sizeof (*reply_obj);
}

/*
 * locator_repl_prepare_force () - prepare required info for each operation
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in):
 *   obj(in): object that describes the current operation
 *   old_recdes(out): original record needed for update operation
 *   recdes(in/out): record to be applied
 *   key_value(in): primary key value
 *   force_scancache(in):
 *   repr_id(in): local representation locator_repl_check_metadata () checked the row against; the image is stamped
 *		  with it
 */
static int
locator_repl_prepare_force (THREAD_ENTRY * thread_p, LC_COPYAREA_ONEOBJ * obj, RECDES * old_recdes, RECDES * recdes,
			    DB_VALUE * key_value, HEAP_SCANCACHE * force_scancache, BTID * rkey_btid, REPR_ID repr_id)
{
  int error_code = NO_ERROR;
  int old_chn = -1;
  SCAN_CODE scan;
  SCAN_OPERATION_TYPE scan_op_type = S_SELECT;

  if (obj->operation == LC_FLUSH_REUSE_OOS)
    {
      /* no record and no row of its own: the heap row that follows takes the reused stub */
      return NO_ERROR;
    }

  if (obj->operation == LC_FLUSH_DELETE)
    {
      scan_op_type = S_DELETE;
    }
  else if (LC_IS_FLUSH_UPDATE (obj->operation) == true)
    {
      scan_op_type = S_UPDATE;
    }

  /* OOS records are not heap records; their leading bytes are OOS_RECORD_HEADER, not a representation id. */
  if (obj->operation != LC_FLUSH_DELETE && !LC_IS_FLUSH_INSERT_OOS (obj->operation))
    {
      if (repr_id == NULL_REPRID || repr_id == 0)
	{
	  assert_release (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CT_INVALID_REPRID, 1, repr_id);
	  return ER_CT_INVALID_REPRID;
	}

      error_code = or_replace_rep_id (recdes, repr_id);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  if (LC_IS_FLUSH_INSERT (obj->operation) == false)
    {
      BTREE_SEARCH found = xbtree_find_unique (thread_p, rkey_btid, scan_op_type, key_value, &obj->class_oid,
					       &obj->oid, true);
      if (found == BTREE_ERROR_OCCURRED && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (found != BTREE_KEY_FOUND)
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_OBJECT_NOT_FOUND, 0);
	  return ER_OBJ_OBJECT_NOT_FOUND;
	}
    }


  if (LC_IS_FLUSH_UPDATE (obj->operation) == true)
    {
      assert (OID_ISNULL (&obj->oid) != true);

      /* The old record is read for its CHN and, without OOS Expand, for the stubs of the OOS columns the master
       * reused (CBRD-26847, CBRD-27230). Keep OOS locator slots in their on-disk form: generic OOS expansion cannot
       * interpret the type-specific header of an Internal LOB chunk. The stubs are read after the modify scan cache
       * releases the page, so the record is copied into the scan cache's area. */
      old_recdes->data = NULL;
      scan =
	heap_get_visible_version (thread_p, &obj->oid, &obj->class_oid, old_recdes, force_scancache, COPY, NULL_CHN,
				  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);

      if (scan != S_SUCCESS)
	{
	  assert (er_errid () != NO_ERROR);
	  error_code = er_errid ();
	  if (error_code == ER_HEAP_UNKNOWN_OBJECT)
	    {
	      er_log_debug (ARG_FILE_LINE, "locator_repl_prepare_force : unknown oid ( %d|%d|%d )\n",
			    obj->oid.pageid, obj->oid.slotid, obj->oid.volid);
	    }

	  return error_code;
	}

      old_chn = or_chn (old_recdes);

      error_code = or_replace_chn (recdes, old_chn + 1);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  return NO_ERROR;
}

/*
 * locator_repl_get_payload() - extract the key, RK descriptor, and row image
 *   return: NO_ERROR or ER_HA_GENERIC_ERROR
 *   area, obj(in): copy area and object location
 *   key, metadata(out): pointers into area; do not free
 *   key_length, metadata_length(out): packed field lengths in bytes
 *   recdes(out): row image after the RK descriptor
 */
static int
locator_repl_get_payload (LC_COPYAREA * area, LC_COPYAREA_ONEOBJ * obj, const char **key, int *key_length,
			  const char **metadata, int *metadata_length, RECDES * recdes)
{
  LC_COPYAREA_MANYOBJS *many = LC_MANYOBJS_PTR_IN_COPYAREA (area);
  char *limit = (char *) LC_FIND_ONEOBJ_PTR_IN_COPYAREA (many, many->num_objs - 1);
  ptrdiff_t available = limit - area->mem;

  if (obj->offset < 0 || obj->length < (int) (2 * OR_INT_SIZE)
      || obj->offset % MAX_ALIGNMENT != 0 || obj->offset > available || obj->length > available - obj->offset)
    {
      goto invalid;
    }
  {
    const char *start = area->mem + obj->offset;
    const char *end = start + obj->length;
    *key_length = OR_GET_INT (start);
    *metadata_length = OR_GET_INT (start + OR_INT_SIZE);
    *key = PTR_ALIGN (start + 2 * OR_INT_SIZE, MAX_ALIGNMENT);

    if (*key_length <= 0 || *metadata_length <= 0 || *key > end || *key_length > end - *key)
      {
	goto invalid;
      }

    *metadata = PTR_ALIGN (*key + *key_length, INT_ALIGNMENT);
    if (*metadata > end || *metadata_length > end - *metadata || !REPL_METADATA_LENGTH_IS_VALID (*metadata_length))
      {
	goto invalid;
      }

    recdes->type = REC_HOME;
    recdes->data = (char *) *metadata + *metadata_length;
    recdes->length = recdes->area_size = CAST_BUFLEN (end - recdes->data);

    if (obj->operation == LC_FLUSH_DELETE && recdes->length != 0)
      {
	goto invalid;
      }

    return NO_ERROR;
  }
invalid:
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid RK metadata replication payload.");
  return ER_HA_GENERIC_ERROR;
}

/*
 * locator_repl_check_metadata() - compare the master's RK with the local RK before row lookup, and the layout the
 *				   master wrote the row image in with the local layout the image will be read in
 *   return: NO_ERROR or an error code
 *   thread_p(in): thread entry
 *   class_oid(in): replicated class
 *   metadata, metadata_length(in): RK digest from the master, followed by its layout digest for a row image
 *   btid(out): selected local RK index for row lookup
 *   repr_id(out): the local representation checked, which locator_repl_prepare_force () stamps on the image
 * Note: The applier holds SCH_S on the class from db_find_class () until it commits, so no DDL replaces the
 *	 representation within the request.
 */
static int
locator_repl_check_metadata (THREAD_ENTRY * thread_p, const OID * class_oid, const DB_VALUE * key_value,
			     const char *metadata, int metadata_length, BTID * btid, REPR_ID * repr_id)
{
  /* locator_repl_get_payload () accepts only the RK digest, or the RK digest and the layout digest */
  assert (metadata != NULL && REPL_METADATA_LENGTH_IS_VALID (metadata_length));

  int cache_index = -1;
  OR_CLASSREP *representation = heap_classrepr_get (thread_p, class_oid, NULL, NULL_REPRID, &cache_index);
  if (representation == NULL)
    {
      int error;
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  char local_digest[REPL_KEY_DIGEST_SIZE];
  const char *layout_digest = REPL_METADATA_LAYOUT_DIGEST (metadata, metadata_length);
  int error = NO_ERROR;
  BTID_SET_NULL (btid);
  *repr_id = representation->id;

  for (int i = 0; i < representation->n_indexes; i++)
    {
      OR_INDEX *index = &representation->indexes[i];
      if (or_is_replication_candidate_key (index))
	{
	  error = repl_get_key_digest (index, local_digest);
	  if (error != NO_ERROR)
	    {
	      goto end;
	    }
	  BTID_COPY (btid, &index->btid);
	  break;
	}
    }

  /* an empty btid means the slave has no RK */
  if (BTID_IS_NULL (btid) || memcmp (metadata, local_digest, REPL_KEY_DIGEST_SIZE) != 0)
    {
      char master_digest_text[64], local_digest_text[64];

      repl_key_describe_digest (metadata, REPL_KEY_DIGEST_SIZE, master_digest_text, sizeof (master_digest_text));
      if (BTID_IS_NULL (btid))
	{
	  snprintf (local_digest_text, sizeof (local_digest_text), "no RK");
	}
      else
	{
	  repl_key_describe_digest (local_digest, REPL_KEY_DIGEST_SIZE, local_digest_text, sizeof (local_digest_text));
	}

      error = locator_repl_report_mismatch (thread_p, "Replication key", class_oid, key_value, master_digest_text,
					    local_digest_text);
    }
  else if (layout_digest != NULL)
    {
      /* the representation the RK was chosen from is the one the image is stamped with in prepare_force */
      error = locator_repl_check_layout (thread_p, class_oid, key_value, representation, layout_digest);
    }

end:
  heap_classrepr_free_and_init (representation, &cache_index);
  return error;
}

/*
 * locator_repl_check_layout() - refuse a row image written in a column layout other than the local one
 *   return: NO_ERROR or ER_HA_GENERIC_ERROR
 *   thread_p(in): thread entry
 *   class_oid(in): replicated class
 *   key_value(in): RK value of the row, for the message
 *   representation(in): latest local representation, the one locator_repl_prepare_force () stamps on the image
 *   master_digest(in): REPL_LAYOUT_DIGEST_SIZE bytes, the layout digest of the master's representation
 * Note: Representation ids are numbered per node and are replaced, not compared. Without this check an image whose
 *	 columns differ from the local ones (a DDL that failed on one node only, a local DDL on the slave) is read in
 *	 the local layout and stored as other values (CBRD-28300). The row is not applied, like an RK mismatch.
 */
static int
locator_repl_check_layout (THREAD_ENTRY * thread_p, const OID * class_oid, const DB_VALUE * key_value,
			   const OR_CLASSREP * representation, const char *master_digest)
{
  char local_digest[REPL_LAYOUT_DIGEST_SIZE];
  int error = repl_get_layout_digest (representation, local_digest);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (memcmp (master_digest, local_digest, REPL_LAYOUT_DIGEST_SIZE) == 0)
    {
      return NO_ERROR;
    }

  char master_digest_text[64], local_digest_text[64];

  repl_key_describe_digest (master_digest, REPL_LAYOUT_DIGEST_SIZE, master_digest_text, sizeof (master_digest_text));
  repl_key_describe_digest (local_digest, REPL_LAYOUT_DIGEST_SIZE, local_digest_text, sizeof (local_digest_text));

  return locator_repl_report_mismatch (thread_p, "Column layout", class_oid, key_value, master_digest_text,
				       local_digest_text);
}

/*
 * locator_repl_report_mismatch() - set the error for a replicated row the slave does not apply
 *   return: ER_HA_GENERIC_ERROR, or the error of reading the class name
 *   thread_p(in): thread entry
 *   what(in): what differs, the head of the message
 *   class_oid(in): replicated class
 *   key_value(in): RK value of the row
 *   master_text, local_text(in): the two digests as text
 * Note: The message names the key value and the two digests; the master's descriptor is not in the log, and either
 *	 side's detail is read from its own catalog.
 */
static int
locator_repl_report_mismatch (THREAD_ENTRY * thread_p, const char *what, const OID * class_oid,
			      const DB_VALUE * key_value, const char *master_text, const char *local_text)
{
  char message[1024];
  char *class_name = NULL;
  char *key_text = NULL;

  int error = heap_get_class_name (thread_p, class_oid, &class_name);
  if (error == NO_ERROR)
    {
      key_text = pr_valstring (key_value);
      snprintf (message, sizeof (message), "%s mismatch for class '%s': key (%s), master (%s), slave (%s)", what,
		class_name ? class_name : "(unknown)", key_text ? key_text : "(unknown)", master_text, local_text);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, message);
      error = ER_HA_GENERIC_ERROR;
    }

  if (key_text != NULL)
    {
      db_private_free (thread_p, key_text);
    }
  if (class_name != NULL)
    {
      shmem_free_and_init (class_name);
    }

  return error;
}

/*
 * locator_repl_get_prior_value () - read the value a _db_serial write-back replaced, packed after the RK digest
 *
 * return: NO_ERROR, or ER_HA_GENERIC_ERROR if it cannot be read
 *
 *   prior_value(out): the cur_val the write-back replaced on the other node
 *   recdes(in/out): in, the bytes after the RK digest, starting with the value; out, the row image after it
 *
 */
static int
locator_repl_get_prior_value (DB_VALUE * prior_value, RECDES * recdes)
{
  char *end = recdes->data + recdes->length;
  char *ptr = PTR_ALIGN (recdes->data, MAX_ALIGNMENT);

  if (ptr > end)
    {
      goto invalid;
    }

  ptr = or_unpack_mem_value (ptr, prior_value);
  if (ptr == NULL || ptr > end)
    {
      goto invalid;
    }

  ptr = PTR_ALIGN (ptr, INT_ALIGNMENT);
  if (ptr > end)
    {
      goto invalid;
    }

  recdes->data = ptr;
  recdes->length = recdes->area_size = CAST_BUFLEN (end - ptr);

  return NO_ERROR;

invalid:
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid serial prior value in data log.");
  return ER_HA_GENERIC_ERROR;
}

/*
 * locator_repl_discard_lob_chains () - Reclaim, when the transaction commits, the internal LOB chains applied for a
 *				        heap row that was refused
 *
 * return	 : error code
 * hfid (in)	 : heap the chunks were applied to
 * chains (in)	 : chains that were waiting for the row
 *
 * Note: The chunks are not in the row's top operation, as they may have come in earlier force calls, so aborting it
 *	 leaves them. The reclaim is a postpone: if the transaction aborts instead, its rollback removes the chunks. A
 *	 chain whose head did not arrive is left alone, as a chain can only be reclaimed from its head.
 */
/* *INDENT-OFF* */
static int
locator_repl_discard_lob_chains (THREAD_ENTRY * thread_p, const HFID * hfid,
				 const cubmem::vector<OOS_REPL_LOB_CHAIN> & chains)
{
  VFID lob_vfid = VFID_INITIALIZER;

  for (const OOS_REPL_LOB_CHAIN & chain : chains)
    {
      if (chain.last_chunk_index != 0)
	{
	  continue;
	}
      if (VFID_ISNULL (&lob_vfid) && !heap_internal_lob_find_vfid (thread_p, hfid, &lob_vfid, false))
	{
	  return locator_oos_repl_fail (ER_FAILED, "failed to find LOB file of a refused replicated row");
	}

      INTERNAL_LOB_LOCATOR locator;
      COPY_OID (&locator.oid, &chain.last_chunk_oid);
      locator.identity_stamp = chain.last_chunk_identity_stamp;
      locator.length = chain.total_data_length;

      int error_code = internal_lob_delete (thread_p, lob_vfid, locator, true);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  return NO_ERROR;
}
/* *INDENT-ON* */

/*
 * xlocator_force () - Updates objects sent by log applier
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   force_area(in): Copy area where objects are placed
 *
 * Note: This function applies all the desired operations on each of
 *              object placed in the force_area.
 */
int
xlocator_repl_force (THREAD_ENTRY * thread_p, LC_COPYAREA * force_area, LC_COPYAREA ** reply_area)
{
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for object */
  RECDES old_recdes = RECDES_INITIALIZER;
  RECDES reply_recdes;		/* Describe copy area for reply */
  int i;
  HEAP_SCANCACHE *force_scancache = NULL;
  HEAP_SCANCACHE scan_cache;
  int force_count;
  LOG_LSA lsa, oneobj_lsa;
  int error_code = NO_ERROR;
  int pruning_type = 0;
  int num_continue_on_error = 0;
  DB_VALUE key_value;
  const char *key_bytes = NULL, *metadata = NULL;
  int key_length = 0, metadata_length = 0;
  BTID rkey_btid;
  REPR_ID repr_id = NULL_REPRID;
  DB_VALUE prior_value;
  bool has_prior_value = false;
  HFID prev_hfid = HFID_INITIALIZER;
  int has_index;
  bool row_topop_active = false;
  bool row_skipped;
  LOG_TDES *repl_tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  HFID row_hfid = HFID_INITIALIZER;
  /* *INDENT-OFF* */
  cubmem::vector<OOS_REPL_LOB_CHAIN> row_lob_chains (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  /* *INDENT-ON* */

  thread_p->clear_oos_tracking ();

  /* need to start a topop to ensure the atomic operation. */
  error_code = xtran_server_start_topop (thread_p, &lsa);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (force_area);

  obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
  obj = LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj);

  HFID_SET_NULL (&prev_hfid);
  db_make_null (&key_value);
  db_make_null (&prior_value);

  LC_RECDES_IN_COPYAREA (*reply_area, &reply_recdes);

  for (i = 0; i < mobjs->num_objs; i++)
    {
      er_clear ();

      /* An error reply packs key_value even when the key was not unpacked; never leave a stale or untyped one. */
      db_make_null (&key_value);

      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);

      int oos_attrid = NULL_ATTRID;
      if (LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  /* The applier carries the typed OOS attribute id in the otherwise unused OID (see locator_cl.c). */
	  oos_attrid = obj->oid.pageid;
	  OID_SET_NULL (&obj->oid);
	}

      has_prior_value = LC_ONEOBJ_HAS_PRIOR_VALUE (obj);

      error_code = heap_get_class_hfid (thread_p, &obj->class_oid, &obj->hfid, NULL);
      if (error_code != NO_ERROR)
	{
	  goto exit_on_error;
	}

      if (HFID_EQ (&prev_hfid, &obj->hfid) != true && force_scancache != NULL)
	{
	  locator_end_force_scan_cache (thread_p, force_scancache);
	  force_scancache = NULL;
	}

      if (force_scancache == NULL)
	{
	  /* Initialize a modify scancache */
	  error_code =
	    locator_start_force_scan_cache (thread_p, &scan_cache, &obj->hfid, &obj->class_oid, SINGLE_ROW_UPDATE);
	  if (error_code != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  force_scancache = &scan_cache;
	  HFID_COPY (&prev_hfid, &obj->hfid);
	}

      /* OOS items and their following heap row are one atomic apply operation. */
      if (!row_topop_active)
	{
	  error_code = xtran_server_start_topop (thread_p, &oneobj_lsa);
	  if (error_code != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  row_topop_active = true;
	}
      else if (!LC_IS_FLUSH_INSERT (obj->operation) && !LC_IS_FLUSH_UPDATE (obj->operation)
	       && !LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  error_code = ER_GENERIC_ERROR;
	  goto exit_on_error;
	}

      row_skipped = false;
      error_code = locator_repl_get_payload (force_area, obj, &key_bytes, &key_length, &metadata,
					     &metadata_length, &recdes);
      if (error_code == NO_ERROR)
	{
	  if (or_unpack_mem_value ((char *) key_bytes, &key_value) == NULL)
	    {
	      /* it may fail without an error set */
	      error_code = (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY) ? ER_OUT_OF_VIRTUAL_MEMORY : ER_HA_GENERIC_ERROR;
	    }
	  if (error_code == ER_HA_GENERIC_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		      "Invalid replication key value in data log.");
	      error_code = ER_HA_GENERIC_ERROR;
	    }
	}
      if (error_code == NO_ERROR && has_prior_value)
	{
	  /* a _db_serial write-back carries the value it replaced between the RK digest and the row image */
	  error_code = locator_repl_get_prior_value (&prior_value, &recdes);
	}
      if (!LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  /* The chunks come before their row, so every chain held now is this row's. Keep them and the heap for a
	   * refusal: the fixup takes the chains off the transaction, and an insert may turn obj->hfid into a
	   * partition's. */
	  row_lob_chains.clear ();
	  if (repl_tdes != NULL)
	    {
	      row_lob_chains = repl_tdes->oos_repl_lob_chains;
	    }
	  HFID_COPY (&row_hfid, &obj->hfid);
	}
      repr_id = NULL_REPRID;
      if (error_code == NO_ERROR && !LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  /* An OOS item is checked with the heap row that follows it: an error on an OOS item aborts the whole force
	   * area (exit_on_error), while an error on the heap row aborts only the row's top operation, the ordinary OOS
	   * items before it included; internal LOB chunks are attached to the outer one and are discarded below. An OOS
	   * file the first OOS item of a heap created stays, empty, as it is created in a system operation of its
	   * own. */
	  error_code = locator_repl_check_metadata (thread_p, &obj->class_oid, &key_value, metadata, metadata_length,
						    &rkey_btid, &repr_id);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = locator_repl_prepare_force (thread_p, obj, &old_recdes, &recdes, &key_value,
						   force_scancache, &rkey_btid, repr_id);
	}
      if (error_code == ER_OBJ_OBJECT_NOT_FOUND && has_prior_value && oid_is_serial (&obj->class_oid))
	{
	  /* not this node's to take; the object counts as applied */
	  er_clear ();
	  serial_repl_skip_missing_row (thread_p, &key_value, &prior_value);
	  error_code = NO_ERROR;
	  row_skipped = true;
	}
      else if (error_code == NO_ERROR)
	{
	  has_index = LC_ONEOBJ_GET_INDEX_FLAG (obj);

	  bool is_heap_insert = !LC_IS_FLUSH_INSERT_OOS (obj->operation) && LC_IS_FLUSH_INSERT (obj->operation);
	  bool is_heap_update = LC_IS_FLUSH_UPDATE (obj->operation);
	  bool has_replicated_oos = !thread_p->oos_oids.empty ();
	  bool has_typed_oos = false;

	for (int attrid:thread_p->oos_attrids)
	    {
	      if (attrid != NULL_ATTRID)
		{
		  has_typed_oos = true;
		  break;
		}
	    }

	  /* An internal LOB chain the transaction is still holding is typed OOS metadata too: its chunks
	   * may have been applied by earlier calls, leaving this one with no OID of its own to look at. */
	  if (!has_typed_oos && repl_tdes != NULL)
	    {
	      has_typed_oos = !repl_tdes->oos_repl_lob_chains.empty ();
	    }

	  if ((is_heap_insert || is_heap_update) && has_replicated_oos && !heap_recdes_contains_oos (&recdes))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		      "replicated OOS records are not referenced by the following heap record");
	      error_code = ER_HA_GENERIC_ERROR;
	      goto exit_on_error;
	    }

	  /* Legacy UPDATE logs did not carry an attribute id and cannot be mapped more safely than the old behavior.
	   * New typed UPDATE logs repair only the changed OOS attributes; INSERT must account for every OOS attribute. */
	  if ((is_heap_insert || (is_heap_update && has_typed_oos)) && heap_recdes_contains_oos (&recdes))
	    {
	      error_code =
		locator_fixup_oos_oids_in_recdes (thread_p, &obj->class_oid, &recdes, is_heap_insert,
						  is_heap_update ? &old_recdes : NULL);
	      if (error_code != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }

	  switch (obj->operation)
	    {
	    case LC_FLUSH_INSERT_OOS:
	    case LC_FLUSH_INSERT_INTERNAL_LOB:
	      error_code = locator_oos_insert_force (thread_p, &obj->class_oid, &recdes, obj->operation, oos_attrid);
	      break;
	    case LC_FLUSH_REUSE_OOS:
	      error_code = locator_repl_publish_reused_oos (thread_p, oos_attrid);
	      break;
	    case LC_FLUSH_INSERT:
	    case LC_FLUSH_INSERT_PRUNE:
	    case LC_FLUSH_INSERT_PRUNE_VERIFY:
	      pruning_type = locator_area_op_to_pruning_type (obj->operation);
	      error_code =
		locator_insert_force (thread_p, &obj->hfid, &obj->class_oid, &obj->oid, &recdes, has_index,
				      SINGLE_ROW_INSERT, force_scancache, &force_count, pruning_type, NULL, NULL,
				      UPDATE_INPLACE_NONE, NULL);

	      if (error_code == NO_ERROR)
		{
		  /* monitor */
		  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_INSERTS);
		}
	      break;

	    case LC_FLUSH_UPDATE:
	    case LC_FLUSH_UPDATE_PRUNE:
	    case LC_FLUSH_UPDATE_PRUNE_VERIFY:
	      {
		RECDES *image_p = &recdes;
		RECDES rebuilt_recdes;
		record_descriptor rebuilt;
		SERIAL_REPL_APPLY apply;
		bool is_serial = oid_is_serial (&obj->class_oid);

		if (is_serial)
		  {
		    if (!serial_repl_prepare (thread_p, &obj->oid, &key_value, &recdes,
					      has_prior_value ? &prior_value : NULL, LC_ONEOBJ_IS_SERIAL_ISSUE (obj),
					      &rebuilt, &apply))
		      {
			row_skipped = true;
			break;	/* not this node's to take; the object counts as applied */
		      }
		    if (apply.rebuilt)
		      {
			rebuilt_recdes = rebuilt.get_recdes ();
			rebuilt_recdes.type = recdes.type;
			image_p = &rebuilt_recdes;
		      }
#if !defined (NDEBUG)
		    if (FI_INSERTED (FI_TEST_SERIAL_REPL_APPLY_HOLD))
		      {
			/* between the checks out of the page latch and the write */
			int hold_seconds = 20;

			(void) FI_TEST_ARG (thread_p, FI_TEST_SERIAL_REPL_APPLY_HOLD, &hold_seconds, 0);
		      }
#endif /* !NDEBUG */
		    thread_p->serial_repl_apply = &apply;
		  }

		pruning_type = locator_area_op_to_pruning_type (obj->operation);
		error_code =
		  locator_update_force (thread_p, &obj->hfid, &obj->class_oid, &obj->oid, NULL, image_p, has_index,
					NULL, 0, SINGLE_ROW_UPDATE, force_scancache, &force_count, false,
					REPL_INFO_TYPE_RBR_NORMAL, pruning_type, NULL, NULL, UPDATE_INPLACE_NONE,
					LOCATOR_LOCK_AT_FORCE, false);

		if (is_serial)
		  {
		    thread_p->serial_repl_apply = NULL;
		    serial_repl_finish (thread_p, &obj->oid, &apply);
		  }
	      }

	      if (error_code == NO_ERROR)
		{
		  /* monitor */
		  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_UPDATES);
		}
	      break;

	    case LC_FLUSH_DELETE:
	      error_code =
		locator_delete_force (thread_p, &obj->hfid, &obj->oid, has_index, SINGLE_ROW_DELETE, force_scancache,
				      &force_count, NULL, LOCATOR_LOCK_AT_FORCE);

	      if (error_code == NO_ERROR)
		{
		  /* monitor */
		  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_DELETES);
		}
	      break;

	    default:
	      /*
	       * Problems forcing the object. Don't known what flush/force operation
	       * to execute on the object... This is a system error...
	       * Maybe, the transaction should be aborted by the caller...Quit..
	       */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_BADFORCE_OPERATION, 4, obj->operation, obj->oid.volid,
		      obj->oid.pageid, obj->oid.slotid);
	      error_code = ER_LC_BADFORCE_OPERATION;
	      break;
	    }			/* end-switch */
	}

      if (error_code != NO_ERROR)
	{
	  if (LC_IS_FLUSH_OOS_ITEM (obj->operation))
	    {
	      /* One failed OOS item invalidates the pending OOS-plus-heap-row apply group. */
	      thread_p->clear_oos_tracking ();
	      goto exit_on_error;
	    }

	  assert (er_errid () != NO_ERROR);

	  /* A deadlock victim must give up its locks. Going on with the next object would make it wait
	   * again with those locks still held, and the cycle it was chosen to break would never clear.
	   * Fail the whole call instead so the client aborts the transaction. exit_on_error aborts the row topop,
	   * then the outer one. */
	  if (ER_IS_ABORTED_DUE_TO_DEADLOCK (er_errid ()))
	    {
	      error_code = er_errid ();
	      goto exit_on_error;
	    }

	  locator_repl_add_error_to_copyarea (reply_area, &reply_recdes, obj, &key_value, er_errid (), er_msg ());

	  error_code = NO_ERROR;
	  num_continue_on_error++;

	  (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &oneobj_lsa);
	  row_topop_active = false;

	  if (!row_lob_chains.empty ())
	    {
	      repl_tdes->oos_repl_lob_chains.clear ();
	      error_code = locator_repl_discard_lob_chains (thread_p, &row_hfid, row_lob_chains);
	      if (error_code != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }
	}
      else if (obj->operation == LC_FLUSH_INSERT_INTERNAL_LOB || !LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  /* A serial row this node does not take counts as applied, but the OOS values sent ahead of it were inserted
	   * in this row topop: abort it so that they do not stay behind unreferenced. Otherwise the topop is attached:
	   * an internal LOB chunk is not held for the row, as its chain may span force calls (OOS_REPL_LOB_CHAIN). */
	  (void) xtran_server_end_topop (thread_p, row_skipped ? LOG_RESULT_TOPOP_ABORT
					 : LOG_RESULT_TOPOP_ATTACH_TO_OUTER, &oneobj_lsa);
	  row_topop_active = false;
	}
      pr_clear_value (&key_value);
      pr_clear_value (&prior_value);

      if (!LC_IS_FLUSH_OOS_ITEM (obj->operation))
	{
	  thread_p->clear_oos_tracking ();
	}
    }

  if (row_topop_active)
    {
      /* The copy-area producer must not split an OOS group from its heap row. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      error_code = ER_GENERIC_ERROR;
      goto exit_on_error;
    }

  if (force_scancache != NULL)
    {
      locator_end_force_scan_cache (thread_p, force_scancache);
    }

  (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ATTACH_TO_OUTER, &lsa);

  if (num_continue_on_error > 0)
    {
      return ER_LC_PARTIALLY_FAILED_TO_FLUSH;
    }

  return error_code;

exit_on_error:
  assert_release (error_code == ER_FAILED || error_code == er_errid ());

  /* Never carry a partial replication-apply OID group beyond an aborted force area.  The internal LOB
   * chains go with them: the abort below undoes the chunks this call inserted, so their OIDs must not be
   * offered to a later chunk as a link target. */
  thread_p->clear_oos_tracking ();
  if (repl_tdes != NULL)
    {
      repl_tdes->oos_repl_lob_chains.clear ();
    }

  if (DB_IS_NULL (&key_value) == false)
    {
      pr_clear_value (&key_value);
    }
  pr_clear_value (&prior_value);

  if (force_scancache != NULL)
    {
      locator_end_force_scan_cache (thread_p, force_scancache);
    }

  if (row_topop_active)
    {
      (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &oneobj_lsa);
    }
  (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &lsa);

  return error_code;
}

/*
 * xlocator_force () - Updates objects placed on page
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   force_area(in): Copy area where objects are placed
 *
 * Note: This function applies all the desired operations on each of
 *              object placed in the force_area.
 */
int
xlocator_force (THREAD_ENTRY * thread_p, LC_COPYAREA * force_area, int num_ignore_error, int *ignore_error_list)
{
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for object */
  int i;
  HEAP_SCANCACHE *force_scancache = NULL;
  HEAP_SCANCACHE scan_cache;
  int force_count;
  LOG_LSA lsa, oneobj_lsa;
  int error_code = NO_ERROR;
  HEAP_OOS_REFERENCE_VECTOR orphan_refs (cubmem::req_heap_id (thread_p != NULL ? thread_p->private_heap_id : (HL_HEAPID) 0, SHMEM_ID_OOS_BESTSPACE));	/* chains of a refused client record, deleted after the abort */
  OID orphan_class_oid = OID_INITIALIZER;
  int pruning_type = 0;
  int has_index;

  /* need to start a topop to ensure the atomic operation. */
  error_code = xtran_server_start_topop (thread_p, &lsa);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (force_area);
  obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
  obj = LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj);
  LC_RECDES_IN_COPYAREA (force_area, &recdes);

  for (i = 0; i < mobjs->num_objs; i++)
    {
      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
      LC_RECDES_TO_GET_ONEOBJ (force_area, obj, &recdes);

      if (i == 0)
	{
	  /*
	   * Initialize a modify scancache
	   */
	  error_code =
	    locator_start_force_scan_cache (thread_p, &scan_cache, &obj->hfid, &obj->class_oid, SINGLE_ROW_UPDATE);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	  force_scancache = &scan_cache;
	}

      has_index = LC_ONEOBJ_GET_INDEX_FLAG (obj);

      thread_p->trigger_involved = LC_ONEOBJ_IS_TRIGGER_INVOLVED (obj);
      thread_p->serial_restart = LC_ONEOBJ_IS_SERIAL_RESTART (obj);

      /* For multi update, we're just interested in the INSERT and DELETE operations here, which were generated by
       * triggers operating on the same class that is being updated; treat these operations as single row and skip all
       * updates. Also, for multi UPDATE operations, the class objects should be flushed here as single row. Instance
       * updates will be handled by locator_force_for_multi_update() */
      if (locator_manyobj_flag_is_set (mobjs, IS_MULTI_UPDATE) && LC_IS_FLUSH_UPDATE (obj->operation)
	  && !OID_EQ (&obj->class_oid, oid_Root_class_oid))
	{
	  continue;
	}

      bool topop_started = false;
      if (LOG_CHECK_LOG_APPLIER (thread_p) || num_ignore_error > 0)
	{
	  error_code = xtran_server_start_topop (thread_p, &oneobj_lsa);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	  else
	    {
	      topop_started = true;
	    }
	}

      /* delete old row must be set to true for system classes and false for others, therefore it must be updated for
       * each object. */

      /* Pruning may change the representation id; keep the caller's copy-area image intact. */
      REPR_ID source_rep_id = recdes.length > 0 && !OID_IS_ROOTOID (&obj->class_oid)
	? or_rep_id (&recdes) : NULL_REPRID;
      RECDES resolved_recdes;
      LC_COPYAREA *resolved_area = NULL;

      switch (obj->operation)
	{
	case LC_FLUSH_INSERT:
	case LC_FLUSH_INSERT_PRUNE:
	case LC_FLUSH_INSERT_PRUNE_VERIFY:
	  {
	    OID lob_class_oid;

	    pruning_type = locator_area_op_to_pruning_type (obj->operation);
	    COPY_OID (&lob_class_oid, &obj->class_oid);
	    if (pruning_type != DB_NOT_PARTITIONED_CLASS)
	      {
		bool class_has_lob = false;

		error_code = locator_class_has_lob_attribute (thread_p, &obj->class_oid, &class_has_lob);
		if (error_code != NO_ERROR)
		  {
		    break;
		  }
		if (class_has_lob)
		  {
		    HFID pruned_hfid;
		    OID superclass_oid;

		    /* a chain belongs to the partition the row lands in, so prune before the LOB values are resolved */
		    error_code =
		      partition_prune_insert (thread_p, &obj->class_oid, &recdes, force_scancache, NULL, pruning_type,
					      &lob_class_oid, &pruned_hfid, &superclass_oid);
		    if (error_code != NO_ERROR)
		      {
			break;
		      }
		  }
	      }
	    error_code =
	      locator_resolve_internal_lob_dml_slots (thread_p, &lob_class_oid, &obj->oid, &recdes, false, true,
						      &resolved_recdes, &resolved_area);
	    if (error_code != NO_ERROR)
	      {
		break;
	      }
	    /* a record rebuilt by the resolve step already holds its chains: finalize only validates it */
	    error_code =
	      locator_insert_force (thread_p, &obj->hfid, &obj->class_oid, &obj->oid, &resolved_recdes, has_index,
				    SINGLE_ROW_INSERT, force_scancache, &force_count, pruning_type, NULL, NULL,
				    UPDATE_INPLACE_NONE, NULL,
				    resolved_area != NULL ? LC_FORCE_FLAG_NONE : LC_FORCE_FLAG_FROM_WORKSPACE,
				    resolved_area == NULL);

	    if (error_code == NO_ERROR)
	      {
		/* monitor */
		perfmon_inc_stat (thread_p, PSTAT_QM_NUM_INSERTS);
	      }
	    else if (resolved_area != NULL && thread_p->internal_lob_adopts_locators
		     && heap_recdes_contains_oos (&resolved_recdes))
	      {
		/* standalone loaddb drops a row whose insert it ignores; the chains it adopted go with it. A failure to
		 * collect them must not replace the insert error. */
		er_stack_push ();
		(void) heap_recdes_get_oos_references (thread_p, &resolved_recdes, orphan_refs);
		er_stack_pop ();
		COPY_OID (&orphan_class_oid, &lob_class_oid);
	      }
	  }
	  break;

	case LC_FLUSH_UPDATE:
	case LC_FLUSH_UPDATE_PRUNE:
	case LC_FLUSH_UPDATE_PRUNE_VERIFY:
#if !defined (NDEBUG)
	  if (FI_INSERTED (FI_TEST_SERIAL_APPLIER_DDL_WRITE_HOLD) && LOG_CHECK_LOG_APPLIER (thread_p)
	      && oid_is_serial (&obj->class_oid))
	    {
	      /* a DDL the log applier runs again: its client read the row, which is not written yet */
	      int hold_seconds = 20;

	      (void) FI_TEST_ARG (thread_p, FI_TEST_SERIAL_APPLIER_DDL_WRITE_HOLD, &hold_seconds, 0);
	    }
#endif /* !NDEBUG */
	  error_code =
	    locator_resolve_internal_lob_dml_slots (thread_p, &obj->class_oid, &obj->oid, &recdes, true, true,
						    &resolved_recdes, &resolved_area);
	  if (error_code != NO_ERROR)
	    {
	      break;
	    }
	  pruning_type = locator_area_op_to_pruning_type (obj->operation);
	  /* a record rebuilt by the resolve step already holds its chains: finalize only validates it */
	  error_code =
	    locator_update_force (thread_p, &obj->hfid, &obj->class_oid, &obj->oid, NULL, &resolved_recdes,
				  has_index, NULL, 0, SINGLE_ROW_UPDATE, force_scancache, &force_count, false,
				  REPL_INFO_TYPE_RBR_NORMAL, pruning_type, NULL, NULL, UPDATE_INPLACE_NONE,
				  LOCATOR_LOCK_AT_FORCE, resolved_area == NULL, NULL, resolved_area == NULL);

	  if (error_code == NO_ERROR)
	    {
	      /* monitor */
	      perfmon_inc_stat (thread_p, PSTAT_QM_NUM_UPDATES);
	    }
	  break;

	case LC_FLUSH_DELETE:
	  error_code =
	    locator_delete_force (thread_p, &obj->hfid, &obj->oid, has_index, SINGLE_ROW_DELETE, force_scancache,
				  &force_count, NULL, LOCATOR_LOCK_AT_FORCE);

	  if (error_code == NO_ERROR)
	    {
	      /* monitor */
	      perfmon_inc_stat (thread_p, PSTAT_QM_NUM_DELETES);
	    }
	  break;

	default:
	  /*
	   * Problems forcing the object. Don't known what flush/force operation
	   * to execute on the object... This is a system error...
	   * Maybe, the transaction should be aborted by the caller...Quit..
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_BADFORCE_OPERATION, 4, obj->operation, obj->oid.volid,
		  obj->oid.pageid, obj->oid.slotid);
	  error_code = ER_LC_BADFORCE_OPERATION;
	  break;
	}			/* end-switch */

      if (resolved_area != NULL)
	{
	  locator_free_copy_area (resolved_area);
	}

      if (source_rep_id != NULL_REPRID)
	{
	  (void) or_replace_rep_id (&recdes, source_rep_id);
	}

      if (error_code != NO_ERROR && catcls_Enable && !oid_is_oos_excluded_class (&obj->class_oid))
	{
	  (void) heap_oos_begin_insert_publication (thread_p);
	}
      thread_p->trigger_involved = false;

      if (LOG_CHECK_LOG_APPLIER (thread_p) || num_ignore_error > 0)
	{
	  bool need_to_abort_oneobj = false;

	  if (error_code != NO_ERROR)
	    {
	      if (LOG_CHECK_LOG_APPLIER (thread_p))
		{
		  need_to_abort_oneobj = true;
		}
	      else
		{
		  error_code = locator_filter_errid (thread_p, num_ignore_error, ignore_error_list);
		  if (error_code == NO_ERROR)
		    {
		      /* error is filtered out */
		      OID_SET_NULL (&obj->oid);
		      need_to_abort_oneobj = true;
		    }
		}
	    }

	  if (topop_started)
	    {
	      LOG_RESULT_TOPOP result_topop =
		need_to_abort_oneobj ? LOG_RESULT_TOPOP_ABORT : LOG_RESULT_TOPOP_ATTACH_TO_OUTER;
	      (void) xtran_server_end_topop (thread_p, result_topop, &oneobj_lsa);
	    }
	  if (need_to_abort_oneobj && !orphan_refs.empty ())
	    {
	      /* the row's own operation is undone, its adopted chains are not: delete them now */
	      (void) locator_delete_orphan_internal_lobs (thread_p, &orphan_class_oid, orphan_refs);
	      orphan_refs.clear ();
	    }
	}

      if (error_code != NO_ERROR)
	{
	  /*
	   * Problems... Maybe, the transaction should
	   * be aborted by the caller...Quit..
	   */
	  goto error;
	}
    }				/* end-for */

  if (force_scancache != NULL)
    {
      locator_end_force_scan_cache (thread_p, force_scancache);
      force_scancache = NULL;
    }

  /* handle multi-update case */
  if (locator_manyobj_flag_is_set (mobjs, IS_MULTI_UPDATE))
    {
      error_code = locator_force_for_multi_update (thread_p, force_area);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }

  thread_p->serial_restart = false;
  thread_p->trigger_involved = false;
  (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ATTACH_TO_OUTER, &lsa);

  return error_code;

error:
  thread_p->serial_restart = false;
  thread_p->trigger_involved = false;

  /* The reevaluation at update phase of update is currently disabled */
  assert (error_code != ER_MVCC_NOT_SATISFIED_REEVALUATION);
  assert_release (error_code == ER_FAILED || error_code == er_errid ());

  if (force_scancache != NULL)
    {
      locator_end_force_scan_cache (thread_p, force_scancache);
    }

  (void) xtran_server_end_topop (thread_p, LOG_RESULT_TOPOP_ABORT, &lsa);

  if (!orphan_refs.empty ())
    {
      (void) locator_delete_orphan_internal_lobs (thread_p, &orphan_class_oid, orphan_refs);
    }
  return error_code;
}

/*
 * locator_allocate_copy_area_by_attr_info () - Transforms attribute
 *              information into a disk representation and allocates a
 *              LC_COPYAREA big enough to fit the representation
 *
 * return: the allocated LC_COPYAREA if all OK, NULL otherwise
 *
 *   attr_info(in/out): Attribute information
 *                      (Set as a side effect to fill the rest of values)
 *   old_recdes(in): The old representation of the object or NULL if this is a
 *                   new object (to be inserted).
 *   new_recdes(in): The resulting new representation of the object.
 *   copyarea_length_hint(in): An estimated size for the LC_COPYAREA or -1 if
 *                             an estimated size is not known.
 *   lob_create_flag(in) :
 *
 * Note: The allocated should be freed by using locator_free_copy_area ()
 */
LC_COPYAREA *
locator_allocate_copy_area_by_attr_info (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info, RECDES * old_recdes,
					 RECDES * new_recdes, const int copyarea_length_hint, int lob_create_flag)
{
  LC_COPYAREA *copyarea = NULL;
  int copyarea_length = copyarea_length_hint <= 0 ? DB_PAGESIZE : copyarea_length_hint;
  SCAN_CODE scan = S_DOESNT_FIT;
  // *INDENT-OFF*
  record_descriptor build_record (cubmem::CSTYLE_BLOCK_ALLOCATOR);
  // *INDENT-ON*

  new_recdes->data = NULL;
  new_recdes->area_size = 0;

  copyarea = locator_allocate_copy_area_by_length (copyarea_length);
  if (copyarea == NULL)
    {
      return NULL;
    }

  assert (copyarea->length > 0);
  build_record.set_external_buffer (copyarea->mem, (size_t) copyarea->length);

  new_recdes->data = copyarea->mem;
  new_recdes->area_size = copyarea->length;

  if (lob_create_flag == LOB_FLAG_EXCLUDE_LOBFILE)
    {
      scan = heap_attrinfo_transform_to_disk_except_lobfile (thread_p, attr_info, old_recdes, &build_record);
    }
  else
    {
      scan = heap_attrinfo_transform_to_disk (thread_p, attr_info, old_recdes, &build_record);
    }
  if (scan != S_SUCCESS)
    {
      /* Get the real length used in the copy area */
      copyarea_length = copyarea->length;
      locator_free_copy_area (copyarea);
      return NULL;
    }

  char *allocated_data = NULL;
  size_t allocated_size = 0;
  build_record.release_buffer (allocated_data, allocated_size);
  if (allocated_data != NULL)
    {
      assert (allocated_size > (size_t) copyarea_length);
      locator_free_copy_area (copyarea);

      copyarea_length = DB_ALIGN ((int) allocated_size, DB_PAGESIZE);
      copyarea = locator_allocate_copy_area_by_length (copyarea_length);
      if (copyarea != NULL)
	{
	  std::memcpy (copyarea->mem, allocated_data, build_record.get_size ());
	}

#if defined (SERVER_MODE)
      {
	cubmem::block tmp_blk
	{
	allocated_size, allocated_data};
	cubmem::CSTYLE_BLOCK_ALLOCATOR.m_dealloc_f (tmp_blk);
      }
#else
      free (allocated_data);	// c-style allocator was used
#endif
      if (copyarea == NULL)
	{
	  /* the area of the first try is gone */
	  new_recdes->data = NULL;
	  new_recdes->area_size = 0;
	  return NULL;
	}
    }

  *new_recdes = build_record.get_recdes ();
  new_recdes->data = copyarea->mem;
  new_recdes->area_size = copyarea->length;
  return copyarea;
}

/*
 * locator_attribute_info_force () - Force an object represented by attribute
 *                                   information structure
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Where of the object
 *   oid(in/out): The object identifier
 *                   (Set as a side effect when operation is insert)
 *   attr_info(in/out): Attribute information
 *                   (Set as a side effect to fill the rest of values)
 *   att_id(in): Updated attr id array
 *   n_att_id(in/out): Updated attr id array length
 *                   (Set as a side effect to fill the rest of values)
 *   operation(in): Type of operation (either LC_FLUSH_INSERT,
 *                   LC_FLUSH_UPDATE, or LC_FLUSH_DELETE)
 *   op_type(in):
 *   scan_cache(in):
 *   force_count(in):
 *   not_check_fk(in):
 *   pruning_type(in):
 *   pcontext(in): partition pruning context
 *   func_preds(in): cached function index expressions
 *   mvcc_reev_data(in): MVCC reevaluation data
 *   force_in_place(in): if UPDATE_INPLACE_NONE then the 'in place' will not be
 *			 forced and the update style will be decided in this
 *			 function. Otherwise the update of the instance will be
 *			 made in place and according to provided style.
 *  lock_policy(in): where the row lock is taken and how long it is kept
 *
 * Note: Force an object represented by an attribute information structure.
 *       For insert the oid is set as a side effect.
 *       For delete, the attr_info does not need to be given.
 */
int
locator_attribute_info_force (THREAD_ENTRY * thread_p, const HFID * hfid, OID * oid, HEAP_CACHE_ATTRINFO * attr_info,
			      ATTR_ID * att_id, int n_att_id, LC_COPYAREA_OPERATION operation, int op_type,
			      HEAP_SCANCACHE * scan_cache, int *force_count, bool not_check_fk,
			      REPL_INFO_TYPE repl_info, int pruning_type, PRUNING_CONTEXT * pcontext,
			      FUNC_PRED_UNPACK_INFO * func_preds, MVCC_REEV_DATA * mvcc_reev_data,
			      UPDATE_INPLACE_STYLE force_update_inplace, RECDES * rec_descriptor,
			      LOCATOR_LOCK_POLICY lock_policy)
{
  /* *INDENT-OFF* */
  std::optional<heap_pending_record> pending;
  /* *INDENT-ON* */
  RECDES new_recdes;
  SCAN_CODE scan = S_SUCCESS;	/* Scan return value for next operation */
  RECDES copy_recdes;
  RECDES *old_recdes = NULL;
  bool reuse_oos_stubs = false;
  int error_code = NO_ERROR;
  HFID class_hfid;
  OID class_oid;
  MVCC_SNAPSHOT *saved_mvcc_snapshot = NULL;

  /*
   * While scanning objects, the given scancache does not fix the last
   * accessed page. So, the object must be copied to the record descriptor.
   */
  copy_recdes.data = NULL;

  /* Backup the provided class_oid and class_hfid because the locator actions bellow will change them if this is a
   * pruning operation. This changes must not be reflected in the calls to this function. */
  HFID_COPY (&class_hfid, hfid);
  if (attr_info != NULL)
    {
      COPY_OID (&class_oid, &attr_info->class_oid);
    }
  switch (operation)
    {
    case LC_FLUSH_UPDATE:
    case LC_FLUSH_UPDATE_PRUNE:
    case LC_FLUSH_UPDATE_PRUNE_VERIFY:
      /* MVCC snapshot no needed for now scan_cache->mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p); */
      if (rec_descriptor != NULL)
	{
	  copy_recdes = *rec_descriptor;
	}
      else if (HEAP_IS_UPDATE_INPLACE (force_update_inplace) || LOCATOR_LOCKED_AT_SELECT (lock_policy))
	{
	  HEAP_GET_CONTEXT context;

	  /* don't consider visiblity, just get the last version of the object */
	  heap_init_get_context (thread_p, &context, oid, &class_oid, &copy_recdes, scan_cache, COPY, NULL_CHN,
				 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  scan = heap_get_last_version (thread_p, &context);
	  heap_clean_get_context (thread_p, &context);

	  /* an in-place update requires the object to be exclusively held by the current transaction. */
	  assert (lock_has_xlock_or_self_lock (thread_p, oid, &class_oid));
	}
      else if (mvcc_reev_data != NULL && mvcc_reev_data->type == REEV_DATA_UPDDEL
	       && !mvcc_is_mvcc_disabled_class (&class_oid))
	{
	  /* The select phase did not lock this row, so another transaction may have changed it since the snapshot.
	   * Reevaluate the predicate and the assignments against the last version: locator_mvcc_reev_cond_assigns ()
	   * rebuilds attr_info, which the record below is built from.  The snapshot stays on the scan cache, unlike
	   * in the branch below: it tells which versions need reevaluating. */
	  mvcc_reev_data->upddel_reev_data->caller_builds_record = true;
	  scan = locator_lock_and_get_object_with_evaluation (thread_p, oid, &class_oid, &copy_recdes, scan_cache, COPY,
							      NULL_CHN, mvcc_reev_data, LOG_ERROR_IF_DELETED,
							      LOCATOR_LOCK_IS_TRANSIENT (lock_policy), true,
							      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  /* the reevaluation data is the statement's, and locator_update_force () wants the record built */
	  mvcc_reev_data->upddel_reev_data->caller_builds_record = false;
	  if (scan == S_SUCCESS && mvcc_reev_data->filter_result == V_FALSE)
	    {
	      /* the last version no longer satisfies the predicate; the lock was given back with the verdict */
	      return ER_MVCC_NOT_SATISFIED_REEVALUATION;
	    }
	}
      else
	{
	  /* The oid has been already locked in select phase, however need to get the last object that may differ by
	   * the current one in case that transaction updates same OID many times during command execution */
	  /* TODO: investigate if this is still true */
	  if (scan_cache && scan_cache->mvcc_snapshot != NULL)
	    {
	      /* Why is snapshot set to NULL? */
	      saved_mvcc_snapshot = scan_cache->mvcc_snapshot;
	      scan_cache->mvcc_snapshot = NULL;
	    }

	  /* not locked at select: lock per the statement's policy; locator_update_force () will not lock again */
	  scan = locator_lock_and_get_object (thread_p, oid, &class_oid, &copy_recdes, scan_cache, X_LOCK, COPY,
					      NULL_CHN, LOG_ERROR_IF_DELETED, LOCATOR_LOCK_IS_TRANSIENT (lock_policy),
					      true, HEAP_RECDES_DONT_CONSUME_RAW_BYTES, NULL);
	  if (saved_mvcc_snapshot != NULL)
	    {
	      scan_cache->mvcc_snapshot = saved_mvcc_snapshot;
	    }
	}

      if (scan == S_SUCCESS)
	{
	  /* do nothing for the moment */
	}
      else if (scan == S_ERROR || scan == S_DOESNT_FIT)
	{
	  /* Whenever an error including an interrupt was broken out, quit the update. */
	  return ER_FAILED;
	}
      else if (scan == S_DOESNT_EXIST)
	{
	  int err_id = er_errid ();
	  if (err_id == ER_HEAP_NODATA_NEWADDRESS)
	    {
	      /* it is an immature record. go ahead to update */
	      er_clear ();	/* clear ER_HEAP_NODATA_NEWADDRESS */
	    }
	  else
	    {
	      return ((err_id == NO_ERROR) ? ER_HEAP_UNKNOWN_OBJECT : err_id);	/* other errors should return S_ERROR? */
	    }
	}
      else if (scan == S_SNAPSHOT_NOT_SATISFIED)
	{
	  return ER_FAILED;
	}
      else
	{
	  assert (false);
	  return ER_FAILED;
	}

      /* a row whose assignments the select phase did not compute is never written with the values it left */
      if (mvcc_reev_data != NULL && mvcc_reev_data->type == REEV_DATA_UPDDEL
	  && mvcc_reev_data->upddel_reev_data->must_recompute && !mvcc_reev_data->upddel_reev_data->recomputed)
	{
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_GENERIC_ERROR;
	}

      old_recdes = &copy_recdes;

      /* old_recdes is the row's latest version, locked above, so a stub it holds names a chain no committed version
       * dropped. An MVCC update copies the stubs of the OOS columns it does not assign: vacuum, not the update,
       * reclaims a chain a later version drops, once no snapshot can read the versions sharing it (CBRD-27230).
       * A stub names a chain of the OOS file of the row's class. heap_oos_finalize_record () keeps it only when the
       * row goes to attr_info's class. When pruning puts the row in another class, such as another partition, or
       * attr_info is a partitioned table's root (ODKU), it writes the value to the destination's OOS file instead
       * (CBRD-28614). */
      reuse_oos_stubs = HEAP_UPDATE_IS_MVCC_OP (!mvcc_is_mvcc_disabled_class (&class_oid), force_update_inplace);

      [[fallthrough]];

    case LC_FLUSH_INSERT:
    case LC_FLUSH_INSERT_PRUNE:
    case LC_FLUSH_INSERT_PRUNE_VERIFY:
      /* *INDENT-OFF* */
      pending.emplace (thread_p);
      /* *INDENT-ON* */

      /* LC_FLUSH_UPDATE falls through into this case, and an update's attr_info holds only the assigned columns,
       * so the partition key need not be there. */
      if (LC_IS_FLUSH_INSERT (operation) && pruning_type != DB_NOT_PARTITIONED_CLASS)
	{
	  /* The preparation below stores Internal LOB values in the files of attr_info's class (OOS values wait for the
	   * routed partition), so prune now and have them stored in the partition's files instead of the root's.
	   * attr_info keeps the root, whose LOB directory takes the BFILE/CFILE files: dropping a partition removes its
	   * LOB directory, even for rows that moved out of it. locator_insert_force () re-prunes the finished record to
	   * the same partition. */
	  OID part_class_oid;
	  HFID part_hfid;

	  COPY_OID (&part_class_oid, &class_oid);
	  HFID_COPY (&part_hfid, &class_hfid);

	  /* The partition key is already materialized here (explicit value, default, or auto-increment assigned by the
	   * executor before this call), so the key can be read without disturbing the record's attribute values. */
	  error_code =
	    partition_prune_insert_attr_info (thread_p, &class_oid, attr_info, pcontext, pruning_type,
					      &part_class_oid, &part_hfid);
	  if (error_code != NO_ERROR)
	    {
	      break;
	    }

	  pending->set_internal_lob_class (part_class_oid);
	}
      else if (attr_info->last_classrepr->has_internal_lob && pruning_type != DB_NOT_PARTITIONED_CLASS
	       && pcontext != NULL && OID_EQ (&class_oid, &pcontext->root_oid))
	{
	  /* An UPDATE runs with the row's own partition as its class, but ODKU on the partitioned table comes with the
	   * root. Store the Internal LOB values where an UPDATE does: in the partition that holds the row. If the row
	   * moves to another partition, locator_update_force () copies them there and drops these. */
	  OID row_class_oid;

	  if (heap_get_class_oid (thread_p, oid, &row_class_oid) != S_SUCCESS)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      break;
	    }

	  pending->set_internal_lob_class (row_class_oid);
	}

      /* *INDENT-OFF* */
      if (pruning_type != DB_NOT_PARTITIONED_CLASS)
	{
	  pending->set_lob_stubs_not_reusable ();
	}
      scan = heap_attrinfo_prepare_record (thread_p, attr_info, old_recdes, &*pending, true, reuse_oos_stubs);
      if (scan != S_SUCCESS)
	{
	  error_code = ER_FAILED;
	  break;
	}
      new_recdes = pending->get_recdes ();
      /* *INDENT-ON* */

      /* Assume that it has indices */
      if (LC_IS_FLUSH_INSERT (operation))
	{
	  error_code =
	    locator_insert_force (thread_p, &class_hfid, &class_oid, oid, &new_recdes, true, op_type, scan_cache,
				  force_count, pruning_type, pcontext, func_preds, UPDATE_INPLACE_NONE, NULL,
				  LC_FORCE_FLAG_NONE, false, &*pending);
	}
      else
	{
	  int has_index;

	  assert (LC_IS_FLUSH_UPDATE (operation));

	  /* MVCC snapshot no needed for now scan_cache->mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p); */
	  has_index = LC_FLAG_HAS_INDEX;
	  if (heap_attrinfo_check_unique_index (thread_p, attr_info, att_id, n_att_id))
	    {
	      has_index |= LC_FLAG_HAS_UNIQUE_INDEX;
	    }

	  error_code =
	    locator_update_force (thread_p, &class_hfid, &class_oid, oid, old_recdes, &new_recdes, has_index,
				  att_id, n_att_id, op_type, scan_cache, force_count, not_check_fk, repl_info,
				  pruning_type, pcontext, mvcc_reev_data, force_update_inplace, lock_policy, false,
				  &*pending);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	    }
	}

      break;

    case LC_FLUSH_DELETE:
      error_code =
	locator_delete_force (thread_p, &class_hfid, oid, true, op_type, scan_cache, force_count, mvcc_reev_data,
			      lock_policy);
      break;

    default:
      /*
       * Problems forcing the object. Don't known what flush/force operation
       * to execute on the object... This is a system error...
       * Maybe, the transaction should be aborted by the caller...Quit..
       */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_BADFORCE_OPERATION, 4, operation, oid->volid, oid->pageid,
	      oid->slotid);
      error_code = ER_LC_BADFORCE_OPERATION;
      break;
    }

  if (error_code != NO_ERROR)
    {
      (void) heap_oos_begin_insert_publication (thread_p);
    }
  return error_code;
}

/*
 * locator_was_index_already_applied () - Check B-Tree was already added
 *                                        or removed entries
 *
 * return: true if index was already applied
 *
 *   index_attrinfo(in): information of indices
 *   btid(in): btid of index
 *   pos(in): index position on indices
 *
 * Note: B-Tree can be shared by constraints (PK, or FK). The shared B-Tree can
 * be added or removed entries one more times during one INSERT or DELETE
 * statement is executing. Therefore, we need to check B-Tree was already added
 * or removed entries.
 */
static bool
locator_was_index_already_applied (HEAP_CACHE_ATTRINFO * index_attrinfo, BTID * btid, int pos)
{
  OR_INDEX *index;
  int i;

  for (i = 0; i < pos; i++)
    {
      index = &(index_attrinfo->last_classrepr->indexes[i]);
      if (BTID_IS_EQUAL (btid, &index->btid))
	{
	  return true;
	}
    }

  return false;
}

/*
 * locator_add_or_remove_index () - Add or remove index entries
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   recdes(in): The object
 *   inst_oid(in): The object identifier
 *   class_oid(in): The class object identifier
 *   is_insert(in): whether to add or remove the object from the indexes
 *   op_type(in):
 *   scan_cache(in):
 *   datayn(in): true if the target object is "data",
 *                false if the target object is "schema"
 *   need_replication(in): true if replication is needed
 *   hfid(in):
 *   func_preds(in): cached function index expressions
 *
 * Note:Either insert indices (in_insert) or delete indices.
 */
int
locator_add_or_remove_index (THREAD_ENTRY * thread_p, RECDES * recdes, OID * inst_oid, OID * class_oid, int is_insert,
			     int op_type, HEAP_SCANCACHE * scan_cache, bool datayn, bool need_replication, HFID * hfid,
			     FUNC_PRED_UNPACK_INFO * func_preds, bool has_BU_lock)
{
  return locator_add_or_remove_index_internal (thread_p, recdes, inst_oid, class_oid, is_insert, op_type, scan_cache,
					       datayn, need_replication, hfid, func_preds, FOR_INSERT_OR_DELETE,
					       has_BU_lock);
}

/*
 * locator_add_or_remove_index_for_moving () - Add or remove index entries
 *                                             To move record between partitions.
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   recdes(in): The object
 *   inst_oid(in): The object identifier
 *   class_oid(in): The class object identifier
 *   is_insert(in): whether to add or remove the object from the indexes
 *   op_type(in):
 *   scan_cache(in):
 *   datayn(in): true if the target object is "data",
 *                false if the target object is "schema"
 *   need_replication(in): true if replication is needed
 *   hfid(in):
 *   func_preds(in): cached function index expressions
 *
 * Note:Either insert indices (in_insert) or delete indices.
 */
static int
locator_add_or_remove_index_for_moving (THREAD_ENTRY * thread_p, RECDES * recdes, OID * inst_oid, OID * class_oid,
					int is_insert, int op_type, HEAP_SCANCACHE * scan_cache, bool datayn,
					bool need_replication, HFID * hfid, FUNC_PRED_UNPACK_INFO * func_preds,
					bool has_BU_lock)
{
  return locator_add_or_remove_index_internal (thread_p, recdes, inst_oid, class_oid, is_insert, op_type, scan_cache,
					       datayn, need_replication, hfid, func_preds, FOR_MOVE, has_BU_lock);
}

/*
 * locator_wset_ensure_key_error () - preserve a lower-layer error or set a writeset key-build error
 *
 * return: error code
 */
static int
locator_wset_ensure_key_error (const char *detail)
{
  int error_code = er_errid ();

  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_WRITESET_KEY_BUILD_FAILED, 1, detail);

  return ER_HA_WRITESET_KEY_BUILD_FAILED;
}

static void
locator_wset_trace_key_source (THREAD_ENTRY * thread_p, LOG_TDES * tdes, const char *operation,
			       const char *image, LOG_WSET_KIND kind, const OID * table_oid,
			       const OID * row_oid, const char *constraint_name, const OID * key_class_oid,
			       const VFID * key_index_vfid)
{
  char *table_name = NULL;

  if (!wset_trace_is_enabled (3) || tdes->wset_fallback || tdes->suppress_replication != 0)
    {
      return;
    }

  /* Trace-only metadata lookup must not replace an error already being handled by the DML path. */
  er_stack_push ();
  (void) heap_get_class_name (thread_p, table_oid, &table_name);
  er_stack_pop ();

  wset_trace_key_source (tdes, operation, image, kind, table_oid, row_oid, table_name, constraint_name,
			 key_class_oid, key_index_vfid);
  if (table_name != NULL)
    {
      shmem_free_and_init (table_name);
    }
}

/*
 * locator_wset_resolve_ref_partition () - point a writeset reference key at the partition that holds the key
 *
 *   key(in): the foreign-key value, without NULL elements
 *   ref_oid(in/out): the referenced class on input, the partition that holds the key on output
 *   ref_btid(in/out): the referenced primary key on input, that partition's primary key on output
 *
 * return: NO_ERROR, or an error code on failure
 *
 * Note: A foreign key names the partitioned class, but the rows of a partitioned parent are stored in its
 *       partitions, each with its own primary key B-tree, and the parent's writer collects its write key with
 *       the partition and that B-tree. The reference key is moved to the partition the key belongs to, the
 *       same way the foreign key check finds the parent row, so that it meets the parent's write key.
 *       A class that is not partitioned is left as it is.
 */
static int
locator_wset_resolve_ref_partition (THREAD_ENTRY * thread_p, DB_VALUE * key, OID * ref_oid, BTID * ref_btid)
{
  OR_CLASSREP *classrepr;
  int classrepr_cacheindex = -1;
  PRUNING_CONTEXT pcontext;
  HFID part_hfid;
  int error_code = NO_ERROR;

  classrepr = heap_classrepr_get (thread_p, ref_oid, NULL, NULL_REPRID, &classrepr_cacheindex);
  if (classrepr == NULL)
    {
      return locator_wset_ensure_key_error ("failed to read referenced parent class");
    }

  if (classrepr->has_partition_info > 0)
    {
      partition_init_pruning_context (&pcontext);
      error_code = partition_load_pruning_context (thread_p, ref_oid, DB_PARTITIONED_CLASS, &pcontext);
      if (error_code == NO_ERROR && pcontext.partitions != NULL)
	{
	  error_code = partition_prune_unique_btid (&pcontext, key, ref_oid, &part_hfid, ref_btid);
	}
      partition_clear_pruning_context (&pcontext);
    }

  heap_classrepr_free_and_init (classrepr, &classrepr_cacheindex);

  return error_code;
}

/*
 * locator_wset_collect_fk_ref () - collect a writeset reference key for a foreign-key index
 *
 *   tdes(in/out): current transaction descriptor
 *   index(in): the index being maintained (only BTREE_FOREIGN_KEY indexes are handled)
 *   key(in/out): the row's foreign-key value, already read from the row for this index; a borrowed domain is
 *                restored before returning
 *   key_domain(in): domain to borrow when a composite key has none
 *   inst_oid(in): the row's OID
 *
 * return: NO_ERROR, or an error code on failure
 *
 * Note: Orders this transaction behind the parent row that owns the referenced primary key by
 *       reproducing the parent's write hash from the child's foreign-key value, packed in the parent
 *       primary-key domain. A NULL foreign key has no parent reference and is skipped, and so is a key that no
 *       partition of a partitioned parent can hold: no parent row can own it, and the foreign key check fails
 *       the statement.
 *       Every failure is returned to locator_collect_wset_key, which decides whether the DML fails or the
 *       transaction is replicated in commit order; a key is never silently omitted.
 */
static int
locator_wset_collect_fk_ref (THREAD_ENTRY * thread_p, LOG_TDES * tdes, OR_INDEX * index, DB_VALUE * key,
			     TP_DOMAIN * key_domain, OID * inst_oid, const OID * table_oid, const char *operation,
			     const char *image)
{
  TP_DOMAIN *parent_pk_domain;
  OID ref_oid;
  BTID ref_btid;
  bool has_null;
  bool lend_domain;
  int error_code;

  assert (index != NULL);
  assert (index->fk != NULL);
  assert (tdes != NULL);
  assert (key != NULL);

  if (tdes->wset_fallback || tdes->suppress_replication != 0)
    {
      return NO_ERROR;
    }

  parent_pk_domain = btree_read_key_type (thread_p, &index->fk->ref_class_pk_btid);
  if (parent_pk_domain == NULL)
    {
      return locator_wset_ensure_key_error ("failed to read referenced parent key domain");
    }

  /* a composite key comes without a domain; reading its elements needs one */
  lend_domain = DB_VALUE_DOMAIN_TYPE (key) == DB_TYPE_MIDXKEY && key->data.midxkey.domain == NULL;
  if (lend_domain)
    {
      if (key_domain == NULL)
	{
	  return locator_wset_ensure_key_error ("failed to read composite foreign key domain");
	}
      key->data.midxkey.domain = key_domain;
    }

  COPY_OID (&ref_oid, &index->fk->ref_class_oid);
  BTID_COPY (&ref_btid, &index->fk->ref_class_pk_btid);

  /* a key with a NULL element references no parent row, and wset_add_ref_key skips it */
  if (index->n_atts > 1)
    {
      has_null = btree_multicol_key_has_null (key);
    }
  else
    {
      has_null = DB_IS_NULL (key);
    }

  if (!has_null)
    {
      error_code = locator_wset_resolve_ref_partition (thread_p, key, &ref_oid, &ref_btid);
      if (error_code != NO_ERROR)
	{
	  goto end;
	}

      /* no partition of the parent holds this key */
      if (OID_ISNULL (&ref_oid))
	{
	  goto end;
	}
    }

  locator_wset_trace_key_source (thread_p, tdes, operation, image, LOG_WSET_KIND_REF, table_oid, inst_oid,
				 index->fk->fkname, &ref_oid, &ref_btid.vfid);
  error_code = wset_add_ref_key (tdes, &ref_oid, &ref_btid.vfid, key, parent_pk_domain);

end:
  if (lend_domain)
    {
      key->data.midxkey.domain = NULL;
    }

  return error_code;
}

/*
 * locator_should_collect_wset () - whether this DML needs writeset collection
 *
 * return: true for replicated DML originating outside the log applier
 */
static bool
locator_should_collect_wset (THREAD_ENTRY * thread_p, bool need_replication)
{
  return need_replication && !LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication ();
}

/*
 * locator_collect_wset_key_internal () - collect one row image's WRITE or foreign-key REF key
 *
 * return: NO_ERROR, or an error code on failure
 *
 *   tdes(in/out): transaction descriptor collecting the keys
 *   attrinfo(in): attribute info identifying the class and its indexes
 *   btid_index(in): index position in attrinfo's class representation
 *   inst_oid(in): row identifier
 *   key(in/out): the row image's key for this index, already extracted; a borrowed domain is restored before
 *                returning
 *   key_domain(in): domain to borrow when a composite key has none
 *   operation(in): INSERT, DELETE or UPDATE, for tracing
 *   image(in): OLD or NEW, for tracing
 *
 * Note: Foreign keys retain their parent-domain conversion and partition resolution in
 *       locator_wset_collect_fk_ref. WRITE keys are hashed with their existing domain, or borrow key_domain
 *       only for this call. Errors are returned to locator_collect_wset_key.
 */
static int
locator_collect_wset_key_internal (THREAD_ENTRY * thread_p, LOG_TDES * tdes, HEAP_CACHE_ATTRINFO * attrinfo,
				   int btid_index, OID * inst_oid, DB_VALUE * key, TP_DOMAIN * key_domain,
				   const char *operation, const char *image)
{
  OR_INDEX *index;
  bool lend_domain;
  int error_code;

  assert (attrinfo != NULL);
  assert (attrinfo->last_classrepr != NULL);
  assert (btid_index >= 0 && btid_index < attrinfo->last_classrepr->n_indexes);

  index = &attrinfo->last_classrepr->indexes[btid_index];
  if (index->type != BTREE_PRIMARY_KEY && index->type != BTREE_UNIQUE
      && index->type != BTREE_REVERSE_UNIQUE && index->type != BTREE_FOREIGN_KEY)
    {
      return NO_ERROR;
    }

  assert (key != NULL);
  if (index->type == BTREE_FOREIGN_KEY)
    {
      return locator_wset_collect_fk_ref (thread_p, tdes, index, key, key_domain, inst_oid, &attrinfo->class_oid,
					  operation, image);
    }

  /* A NULL unique key, or a composite one with every column NULL, is not stored in the B-tree and cannot conflict
   * with another row (the same test as the unique check), so it orders nothing. A PRIMARY KEY is never NULL. */
  if (db_value_is_null (key) || btree_multicol_key_is_null (key))
    {
      return NO_ERROR;
    }

  lend_domain = DB_VALUE_DOMAIN_TYPE (key) == DB_TYPE_MIDXKEY && key->data.midxkey.domain == NULL;
  if (lend_domain)
    {
      if (key_domain == NULL)
	{
	  return locator_wset_ensure_key_error ("failed to read composite unique key domain");
	}
      key->data.midxkey.domain = key_domain;
    }

  locator_wset_trace_key_source (thread_p, tdes, operation, image, LOG_WSET_KIND_WRITE, &attrinfo->class_oid,
				 inst_oid, index->btname, &attrinfo->class_oid, &index->btid.vfid);
  error_code = wset_add_write_key (tdes, &attrinfo->class_oid, &index->btid.vfid, key);
  if (lend_domain)
    {
      key->data.midxkey.domain = NULL;
    }

  return error_code;
}

/*
 * locator_wset_fall_back_on_key_error () - replicate the transaction in commit order when a writeset key could not
 *                                          be collected for want of memory or a key image
 *
 * return: NO_ERROR when the transaction falls back, otherwise error_code
 *
 *   tdes(in/out): the transaction collecting the key
 *   error_code(in): the collection's result
 *   operation(in), image(in): the DML and row image, for the log
 *
 * Note: The writeset only orders replication, so a key that is missing because memory ran out or its image could
 *       not be built (ER_HA_WRITESET_KEY_BUILD_FAILED) does not fail the DML: the transaction drops its keys and is
 *       replicated in commit order, as for a NaN key or the per-transaction key limit. Any other error (an
 *       interrupt, a page that cannot be read, a lock or a timeout) also fails the statement on its own, so it is
 *       returned.
 */
static int
locator_wset_fall_back_on_key_error (LOG_TDES * tdes, int error_code, const char *operation, const char *image)
{
  if (error_code != ER_OUT_OF_VIRTUAL_MEMORY && error_code != ER_HA_WRITESET_KEY_BUILD_FAILED)
    {
      return error_code;
    }

  er_log_debug (ARG_FILE_LINE, "writeset key of %s (%s) not collected, error %d: commit order\n", operation, image,
		error_code);
  er_clear ();
  wset_switch_to_commit_order (tdes, WSET_FALLBACK_KEY_UNAVAILABLE);

  return NO_ERROR;
}

/*
 * locator_collect_wset_key () - collect one row image's WRITE or foreign-key REF key
 *
 * return: NO_ERROR, or an error code on failure
 *
 *   need_replication(in): whether this DML needs replication (false for schema objects)
 *   (other arguments as in locator_collect_wset_key_internal)
 *
 * Note: A key that cannot be collected for want of memory or a key image sends the transaction to commit order
 *       instead of failing the DML (locator_wset_fall_back_on_key_error).
 */
static int
locator_collect_wset_key (THREAD_ENTRY * thread_p, bool need_replication, HEAP_CACHE_ATTRINFO * attrinfo,
			  int btid_index, OID * inst_oid, DB_VALUE * key, TP_DOMAIN * key_domain, const char *operation,
			  const char *image)
{
  LOG_TDES *tdes;
  int error_code;

  if (!locator_should_collect_wset (thread_p, need_replication))
    {
      return NO_ERROR;
    }

  tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  assert (tdes != NULL);

  error_code = locator_collect_wset_key_internal (thread_p, tdes, attrinfo, btid_index, inst_oid, key, key_domain,
						  operation, image);
  if (error_code == NO_ERROR)
    {
      return NO_ERROR;
    }

  return locator_wset_fall_back_on_key_error (tdes, error_code, operation, image);
}

/*
 * locator_wset_same_key_image () - whether the old and the new key of an UPDATE are the same value, byte for byte
 *
 * return: true when they are; false when they differ or this cannot tell cheaply
 *
 *   old_key(in): the old row image's key for one index
 *   new_key(in): the new row image's key for the same index
 *
 * Note: Not a collation compare: two strings the index takes as equal but stored with other bytes are not the
 *       same image. A composite key is the same image when its buffer, domain and column count are; a string
 *       when its type, codeset, collation, precision and bytes are; an integer when its value is. Any other
 *       type answers false. A false answer only costs the hashing it would save, so the check stays cheap: the
 *       sizes are compared before the bytes.
 */
static bool
locator_wset_same_key_image (const DB_VALUE * old_key, const DB_VALUE * new_key)
{
  DB_TYPE type = DB_VALUE_DOMAIN_TYPE (old_key);

  if (type != DB_VALUE_DOMAIN_TYPE (new_key) || DB_IS_NULL (old_key) || DB_IS_NULL (new_key))
    {
      return false;
    }

  switch (type)
    {
    case DB_TYPE_MIDXKEY:
      {
	const DB_MIDXKEY *old_midxkey = &old_key->data.midxkey;
	const DB_MIDXKEY *new_midxkey = &new_key->data.midxkey;

	return (old_midxkey->size == new_midxkey->size && old_midxkey->ncolumns == new_midxkey->ncolumns
		&& old_midxkey->domain == new_midxkey->domain
		&& old_midxkey->min_max_val.position == new_midxkey->min_max_val.position
		&& old_midxkey->min_max_val.type == new_midxkey->min_max_val.type
		&& old_midxkey->buf != NULL && new_midxkey->buf != NULL
		&& memcmp (old_midxkey->buf, new_midxkey->buf, (size_t) old_midxkey->size) == 0);
      }

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      {
	int size = db_get_string_size (old_key);
	const char *old_str;
	const char *new_str;

	if (size != db_get_string_size (new_key) || db_get_string_codeset (old_key) != db_get_string_codeset (new_key)
	    || db_get_string_collation (old_key) != db_get_string_collation (new_key)
	    || db_value_precision (old_key) != db_value_precision (new_key))
	  {
	    return false;
	  }
	old_str = db_get_string (old_key);
	new_str = db_get_string (new_key);

	return (old_str != NULL && new_str != NULL && memcmp (old_str, new_str, (size_t) size) == 0);
      }

    case DB_TYPE_INTEGER:
      return db_get_int (old_key) == db_get_int (new_key);

    case DB_TYPE_SMALLINT:
      return db_get_short (old_key) == db_get_short (new_key);

    case DB_TYPE_BIGINT:
      return db_get_bigint (old_key) == db_get_bigint (new_key);

    default:
      return false;
    }
}

/*
 * locator_collect_wset_update_keys () - collect the writeset keys of an UPDATE's old and new row images for one
 *                                      index
 *
 * return: NO_ERROR, or an error code on failure
 *
 *   need_replication(in): whether this DML needs replication (false for schema objects)
 *   old_attrinfo(in): attribute info of the old row image
 *   new_attrinfo(in): attribute info of the new row image
 *   btid_index(in): index position in the class representation
 *   inst_oid(in): row identifier
 *   old_key(in/out): the old row image's key for this index
 *   new_key(in/out): the new row image's key for this index
 *   key_domain(in): domain to borrow when a composite key has none
 *
 * Note: Both images are collected even when the key did not change, as the dependency check expects. When the
 *       two keys are the same bytes (locator_wset_same_key_image) and the index is the same, collecting the new
 *       image would hash the same value of the same index again and append the same entries (WRITE, or the REF
 *       of a foreign key, the same partition of the same parent), with nothing logged in between: the entries the
 *       old image appended are appended again instead (wset_repeat_keys), which keeps the writeset as it was
 *       without hashing the key twice. A writeset trace at level 2 or more, which prints each collected key and
 *       its source, collects the new image as before.
 */
static int
locator_collect_wset_update_keys (THREAD_ENTRY * thread_p, bool need_replication, HEAP_CACHE_ATTRINFO * old_attrinfo,
				  HEAP_CACHE_ATTRINFO * new_attrinfo, int btid_index, OID * inst_oid,
				  DB_VALUE * old_key, DB_VALUE * new_key, TP_DOMAIN * key_domain)
{
  LOG_TDES *tdes;
  size_t key_begin;
  int error_code;

  if (!locator_should_collect_wset (thread_p, need_replication))
    {
      return NO_ERROR;
    }

  tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  assert (tdes != NULL);

  key_begin = tdes->wset_entries.size ();
  error_code = locator_collect_wset_key (thread_p, need_replication, old_attrinfo, btid_index, inst_oid, old_key,
					 key_domain, "UPDATE", "OLD");
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (!tdes->wset_fallback && !wset_trace_is_enabled (2) && locator_wset_same_key_image (old_key, new_key)
      && BTID_IS_EQUAL (&old_attrinfo->last_classrepr->indexes[btid_index].btid,
			&new_attrinfo->last_classrepr->indexes[btid_index].btid))
    {
      error_code = wset_repeat_keys (tdes, key_begin);
      if (error_code == NO_ERROR)
	{
	  return NO_ERROR;
	}

      return locator_wset_fall_back_on_key_error (tdes, error_code, "UPDATE", "NEW");
    }

  return locator_collect_wset_key (thread_p, need_replication, new_attrinfo, btid_index, inst_oid, new_key,
				   key_domain, "UPDATE", "NEW");
}

/*
 * locator_add_or_remove_index_internal () - helper function for
 *                                     locator_add_or_remove_index () and
 *                                     locator_add_or_remove_index_for_moving ()
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   recdes(in): The object
 *   inst_oid(in): The object identifier
 *   class_oid(in): The class object identifier
 *   is_insert(in): whether to add or remove the object from the indexes
 *   op_type(in):
 *   scan_cache(in):
 *   datayn(in): true if the target object is "data",
 *                false if the target object is "schema"
 *   need_replication(in): true if replication is needed
 *   hfid(in):
 *   func_preds(in): cached function index expressions
 *   idx_action_flag(in): is moving record between partitioned table?
 *			 If FOR_MOVE, this delete(&insert) is caused by
 *			 'UPDATE ... SET ...', NOT 'DELETE FROM ...'
 *
 * Note:Either insert indices (in_insert) or delete indices.
 */
static int
locator_add_or_remove_index_internal (THREAD_ENTRY * thread_p, RECDES * recdes, OID * inst_oid, OID * class_oid,
				      int is_insert, int op_type, HEAP_SCANCACHE * scan_cache, bool datayn,
				      bool need_replication, HFID * hfid, FUNC_PRED_UNPACK_INFO * func_preds,
				      LOCATOR_INDEX_ACTION_FLAG idx_action_flag, bool has_BU_lock)
{
  int num_found;
  int i, num_btids;
  HEAP_CACHE_ATTRINFO index_attrinfo;
  BTID btid;
  DB_VALUE *key_dbvalue, *key_ins_del = NULL;
  DB_VALUE dbvalue;
  TP_DOMAIN *key_domain = NULL;
  bool collect_wset;
  int unique_pk;
  btree_unique_stats *unique_stat_info;
  HEAP_IDX_ELEMENTS_INFO idx_info;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf;
  OR_INDEX *index;
  int error_code = NO_ERROR;
  OR_PREDICATE *or_pred = NULL;
  DB_LOGICAL ev_res = V_UNKNOWN;
  bool use_mvcc = false;
  MVCCID mvccid;
  MVCC_REC_HEADER *p_mvcc_rec_header = NULL;
  bool classname_was_alloced = false;
  bool replicated = false;

/* temporary disable standalone optimization (non-mvcc insert/delete style).
 * Must be activated when dynamic heap is introduced */
/* #if defined (SERVER_MODE) */
  MVCC_REC_HEADER mvcc_rec_header[2];
/* #endif */

#if defined(ENABLE_SYSTEMTAP)
  const char *classname = scan_cache->node.classname;
#endif /* ENABLE_SYSTEMTAP */

  assert_release (class_oid != NULL);
  assert_release (!OID_ISNULL (class_oid));

  key_dbvalue = NULL;
  db_make_null (&dbvalue);

  aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);

#if defined(SERVER_MODE)
  if (!mvcc_is_mvcc_disabled_class (class_oid) && !has_BU_lock)
    {
      /* Use MVCC if it's not disabled for current class */
      use_mvcc = true;
      mvccid = logtb_get_current_mvccid (thread_p);
    }
#endif /* SERVER_MODE */

  /*
   *  Populate the index_attrinfo structure.
   *  Return the number of indexed attributes found.
   */
  num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &index_attrinfo, &idx_info);
  num_btids = idx_info.num_btids;

  if (num_found == 0)
    {
      return NO_ERROR;
    }
  else if (num_found < 0)
    {
      return ER_FAILED;
    }

  /*
   *  At this point, there are indices and the index attrinfo has
   *  been initialized
   *
   *  Read the values of the indexed attributes
   */
  if (idx_info.has_single_col)
    {
      error_code = heap_attrinfo_read_dbvalues (thread_p, inst_oid, recdes, &index_attrinfo);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }

#if defined(ENABLE_SYSTEMTAP)
  if (classname == NULL)
    {
      char *heap_class_name = NULL;
      if (heap_get_class_name (thread_p, class_oid, &heap_class_name) != NO_ERROR || heap_class_name == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto error;
	}

      classname = heap_class_name;
      classname_was_alloced = true;
    }

  assert (classname != NULL);
#endif /* ENABLE_SYSTEMTAP */

  for (i = 0; i < num_btids; i++)
    {
      index = &(index_attrinfo.last_classrepr->indexes[i]);
      or_pred = index->filter_predicate;
      if (or_pred && or_pred->pred_stream)
	{
	  error_code =
	    locator_eval_filter_predicate (thread_p, &index->btid, or_pred, class_oid, &inst_oid, 1, &recdes, &ev_res);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	  else if (ev_res != V_TRUE)
	    {
	      continue;
	    }
	}
      /*
       *  Generate a B-tree key contained in a DB_VALUE and return a
       *  pointer to it.
       */
      collect_wset = locator_should_collect_wset (thread_p, datayn && need_replication);
      key_domain = NULL;
      key_dbvalue =
	heap_attrvalue_get_key (thread_p, i, &index_attrinfo, recdes, &btid, &dbvalue, aligned_buf,
				(func_preds ? &func_preds[i] : NULL), collect_wset ? &key_domain : NULL);
      if (key_dbvalue == NULL)
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      if (i < 1 || !locator_was_index_already_applied (&index_attrinfo, &index->btid, i))
	{
	  if (scan_cache == NULL)
	    {
	      unique_stat_info = NULL;
	    }
	  else
	    {
	      if (op_type == MULTI_ROW_UPDATE || op_type == MULTI_ROW_INSERT || op_type == MULTI_ROW_DELETE)
		{
		  assert (scan_cache->m_index_stats != NULL);
		  unique_stat_info = &scan_cache->m_index_stats->get_stats_of (index->btid);
		}
	      else
		{
		  unique_stat_info = NULL;
		}
	    }
	  if (use_mvcc)
	    {
	      btree_set_mvcc_header_ids_for_update (thread_p, !is_insert, is_insert, &mvccid, mvcc_rec_header);
	      p_mvcc_rec_header = mvcc_rec_header;
	    }

	  unique_pk = 0;
	  if (index->type == BTREE_UNIQUE || index->type == BTREE_REVERSE_UNIQUE)
	    {
	      unique_pk = BTREE_CONSTRAINT_UNIQUE;
	    }
	  else if (index->type == BTREE_PRIMARY_KEY)
	    {
	      unique_pk = BTREE_CONSTRAINT_UNIQUE | BTREE_CONSTRAINT_PRIMARY_KEY;
	    }

	  /* recdes is the new row image for INSERT and the pre-delete row image for DELETE, so
	   * key_dbvalue is already the corresponding new or old index key. */
	  error_code = locator_collect_wset_key (thread_p, datayn && need_replication, &index_attrinfo, i,
						 inst_oid, key_dbvalue, key_domain,
						 is_insert ? "INSERT" : "DELETE", is_insert ? "NEW" : "OLD");
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  if (is_insert)
	    {
#if defined(ENABLE_SYSTEMTAP)
	      CUBRID_IDX_INSERT_START (classname, index->btname);
#endif /* ENABLE_SYSTEMTAP */

	      if (index->index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
		{
		  /* Online index is currently loading. */
		  error_code =
		    btree_online_index_dispatcher (thread_p, &btid, key_dbvalue, class_oid, inst_oid, unique_pk,
						   BTREE_OP_ONLINE_INDEX_TRAN_INSERT, NULL);
		}
	      else
		{
		  error_code =
		    btree_insert (thread_p, &btid, key_dbvalue, class_oid, inst_oid, op_type, unique_stat_info,
				  &unique_pk, p_mvcc_rec_header);
		}
#if defined(ENABLE_SYSTEMTAP)
	      CUBRID_IDX_INSERT_END (classname, index->btname, (error_code != NO_ERROR));
#endif /* ENABLE_SYSTEMTAP */
	    }
	  else
	    {
#if defined(ENABLE_SYSTEMTAP)
	      CUBRID_IDX_DELETE_START (classname, index->btname);
#endif /* ENABLE_SYSTEMTAP */

	      if (use_mvcc == true)
		{
		  if (index->index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
		    {
		      /* Online index is currently loading. */
		      error_code =
			btree_online_index_dispatcher (thread_p, &btid, key_dbvalue, class_oid, inst_oid,
						       unique_pk, BTREE_OP_ONLINE_INDEX_TRAN_DELETE, NULL);
		    }
		  else
		    {
		      /* in MVCC logical deletion means MVCC DEL_ID insertion */
		      error_code =
			btree_mvcc_delete (thread_p, &btid, key_dbvalue, class_oid, inst_oid, op_type, unique_stat_info,
					   &unique_pk, p_mvcc_rec_header);
		    }
		}
	      else
		{
		  error_code =
		    btree_physical_delete (thread_p, &btid, key_dbvalue, inst_oid, class_oid, &unique_pk, op_type,
					   unique_stat_info);
		  if (error_code != NO_ERROR)
		    {
		      ASSERT_ERROR ();

#if defined(ENABLE_SYSTEMTAP)
		      CUBRID_IDX_DELETE_END (classname, index->btname, 1);
#endif /* ENABLE_SYSTEMTAP */

		      goto error;
		    }
		}
#if defined(ENABLE_SYSTEMTAP)
	      CUBRID_IDX_DELETE_END (classname, index->btname, (error_code != NO_ERROR));
#endif /* ENABLE_SYSTEMTAP */

	    }
	}
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error;
	}

      if (!locator_Dont_check_foreign_key && index->type == BTREE_PRIMARY_KEY && index->fk)
	{
	  /* actually key_prefix_length is -1 for BTREE_PRIMARY_KEY; must be changed when key_prefix_length will be
	   * added to FK and PK */
	  if (is_insert)
	    {
	      ;			/* nop */
	    }
	  else
	    {
	      /* Scan for children only after btree_mvcc_delete () above delete-marked the key: a child's foreign-key
	       * check takes no lock on this row and must meet that mark. */
	      if (idx_action_flag == FOR_MOVE)
		{
		  /* This delete is caused by 'UPDATE ... SET ...' between partitioned tables. It first delete a
		   * record in a partitioned table and insert a record in another partitioned table. It should check
		   * the 'ON UPDATE ...' condition, not check 'ON DELETE ...' condition. */
		  error_code = locator_check_primary_key_update (thread_p, index, key_dbvalue, NULL, NULL);
		}
	      else
		{
		  error_code = locator_check_primary_key_delete (thread_p, index, key_dbvalue);
		}
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }
	}

      /*
       * for replication,
       * Following step would be executed only when the target index is a
       * primary key.
       * The right place to insert a replication log info is here
       * to avoid another "fetching key values"
       * Generates the replication log info. for data insert/delete
       * for the update cases, refer to locator_update_force()
       */
      /*TODO: We need to review a method to record replication logs only when the replication key (RK) has already been determined, instead of checking all RK candidates and handling the replicated flag. 
         Also, a comprehensive refactoring of replication-related operations and variables, including need_replication, is required(EPIC CBRD-26096). */
      if (error_code == NO_ERROR && need_replication && !replicated
	  && or_is_replication_candidate_key (index)
	  && !LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true)
	{
	  bool repl_on = false;

	  error_code = heap_get_class_repl_on (thread_p, class_oid, &repl_on);
	  if (error_code == NO_ERROR && repl_on)
	    {
	      /* OOS replication records describe an inserted post-image. A delete only needs its primary key;
	       * partition moves have already consumed the OOS insert LSAs while inserting the destination row. */
	      if (is_insert && heap_recdes_contains_oos (recdes))
		{
		  error_code = locator_repl_log_oos_inserts (thread_p, class_oid, key_dbvalue, index);
		  if (error_code != NO_ERROR)
		    {
		      goto error;
		    }
		}

	      error_code =
		repl_log_insert (thread_p, class_oid, inst_oid,
				 datayn ? LOG_REPLICATION_DATA : LOG_REPLICATION_STATEMENT,
				 is_insert ? RVREPL_DATA_INSERT : RVREPL_DATA_DELETE, key_dbvalue,
				 index, is_insert ? index_attrinfo.last_classrepr : NULL, REPL_INFO_TYPE_RBR_NORMAL);
	      replicated = true;
	    }
	}
      if (error_code != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  goto error;
	}
      if (key_dbvalue == &dbvalue)
	{
	  pr_clear_value (&dbvalue);
	  key_dbvalue = NULL;
	}
    }

error:

  heap_attrinfo_end (thread_p, &index_attrinfo);

  if (key_dbvalue == &dbvalue)
    {
      pr_clear_value (&dbvalue);
      key_dbvalue = NULL;
    }

#if defined(ENABLE_SYSTEMTAP)
  if (classname != NULL && classname_was_alloced)
    {
      shmem_free_and_init (classname);
    }
#endif /* ENABLE_SYSTEMTAP */

  return error_code;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * locator_make_midxkey_domain () -
 *
 * return:
 *
 *   index(in):
 */
static TP_DOMAIN *
locator_make_midxkey_domain (OR_INDEX * index)
{
  TP_DOMAIN *set_domain;
  TP_DOMAIN *domain = NULL;

  OR_ATTRIBUTE **atts;
  int num_atts, i;

  if (index == NULL || index->n_atts < 2)
    {
      return NULL;
    }

  num_atts = index->n_atts;
  atts = index->atts;

  set_domain = NULL;
  for (i = 0; i < num_atts; i++)
    {
      if (i == 0)
	{
	  set_domain = tp_domain_copy (atts[i]->domain, 0);
	  if (set_domain == NULL)
	    {
	      return NULL;
	    }
	  domain = set_domain;
	}
      else
	{
	  domain->next = tp_domain_copy (atts[i]->domain, 0);
	  if (domain->next == NULL)
	    {
	      goto error;
	    }
	  domain = domain->next;
	}
    }

  domain = tp_domain_construct (DB_TYPE_MIDXKEY, (DB_OBJECT *) 0, num_atts, 0, set_domain);

  if (domain)
    {
      return tp_domain_cache (domain);
    }
  else
    {
      goto error;
    }

error:

  if (set_domain)
    {
      TP_DOMAIN *td, *next;

      /* tp_domain_free(set_domain); */
      for (td = set_domain, next = NULL; td != NULL; td = next)
	{
	  next = td->next;
	  tp_domain_free (td);
	}
    }

  return NULL;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * locator_eval_filter_predicate () - evaluate index filter predicate
 *
 *   return: error code
 *
 *   btid(in): btid of index
 *   or_pred(in): index filter predicate
 *   class_oid(in): object identifier of the class
 *   inst_oids(in): object identifiers of the instances
 *   num_insts(in): the length of inst_oids, recs, results
 *   recs(in): record descriptors
 *   results(out): predicate evaluation results
 */
static int
locator_eval_filter_predicate (THREAD_ENTRY * thread_p, BTID * btid, OR_PREDICATE * or_pred, OID * class_oid,
			       OID ** inst_oids, int num_insts, RECDES ** recs, DB_LOGICAL * results)
{
  int i;
  PRED_EXPR_WITH_CONTEXT *pred_filter = NULL;
  PR_EVAL_FNC filter_eval_func = NULL;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  HL_HEAPID old_pri_heap_id = HL_NULL_HEAPID;
  int error_code = NO_ERROR;

  if (or_pred == NULL || class_oid == NULL || recs == NULL || inst_oids == NULL || num_insts <= 0 || results == NULL
      || or_pred->pred_stream == NULL || btid == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  error_code = fpcache_claim (thread_p, btid, or_pred, &pred_filter);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  assert (pred_filter != NULL);

  error_code =
    heap_attrinfo_start (thread_p, class_oid, pred_filter->num_attrs_pred, pred_filter->attrids_pred,
			 pred_filter->cache_pred);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }
  filter_eval_func = eval_fnc (thread_p, pred_filter->pred, &single_node_type);
  assert (filter_eval_func != NULL);

  for (i = 0; i < num_insts; i++)
    {
      error_code = heap_attrinfo_read_dbvalues (thread_p, inst_oids[i], recs[i], pred_filter->cache_pred);
      if (error_code != NO_ERROR)
	{
	  goto end;
	}

      /* use filter-predicate cache shared heap for memory allocation */
      old_pri_heap_id = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_FPCACHE_META));
      results[i] = (*filter_eval_func) (thread_p, pred_filter->pred, NULL, inst_oids[i]);
      if (results[i] == V_ERROR)
	{
	  /* restore private heap */
	  (void) db_change_private_heap (thread_p, old_pri_heap_id);
	  error_code = ER_FAILED;
	  goto end;
	}
      /* restore private heap */
      (void) db_change_private_heap (thread_p, old_pri_heap_id);
    }

end:
  if (pred_filter)
    {
      heap_attrinfo_end (thread_p, pred_filter->cache_pred);
      /* Except for db_value regu variable, all regu variables from pred expression are cleared. */
      old_pri_heap_id = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_FPCACHE_META));
      qexec_clear_pred_context (thread_p, pred_filter, false);
      (void) db_change_private_heap (thread_p, old_pri_heap_id);
    }

  fpcache_retire (thread_p, class_oid, btid, pred_filter);
  return error_code;
}

/*
 * locator_find_replication_key_index () - find the index whose key identifies a row of the class in the replication log
 *
 * return: NO_ERROR or error code
 *   rk_index(out): its position in the representation, or -1 when the change of the row is not replicated
 */
static int
locator_find_replication_key_index (THREAD_ENTRY * thread_p, const OID * class_oid, OR_CLASSREP * classrep,
				    const REPL_INFO * repl_info, int *rk_index)
{
  bool repl_on = false;
  int i, error_code;

  *rk_index = -1;
  if (repl_info == NULL || !locator_should_collect_wset (thread_p, repl_info->need_replication))
    {
      return NO_ERROR;
    }

  for (i = 0; i < classrep->n_indexes; i++)
    {
      if (or_is_replication_candidate_key (&classrep->indexes[i]))
	{
	  /* A class-record fetch failure here can carry a real error such as ER_INTERRUPTED
	   * (e.g. the transaction was killed); propagate it instead of dropping it. */
	  error_code = heap_get_class_repl_on (thread_p, class_oid, &repl_on);
	  if (error_code == NO_ERROR && repl_on)
	    {
	      *rk_index = i;
	    }
	  return error_code;
	}
    }
  return NO_ERROR;
}

/*
 * locator_repl_log_update () - write the replication records of an updated row
 *
 * return: NO_ERROR or error code
 *   new_attrinfo(in): index values of the new row, or NULL when the UPDATE changes no key: the key of the old row is
 *		       then the key of both rows, and old_attrinfo holds no values yet
 *   rk_index(in): what locator_find_replication_key_index () found
 *   old_key(in): replication key of the old row if the caller has it, or NULL
 */
static int
locator_repl_log_update (THREAD_ENTRY * thread_p, OID * class_oid, OID * oid, RECDES * old_recdes, RECDES * new_recdes,
			 HEAP_CACHE_ATTRINFO * old_attrinfo, HEAP_CACHE_ATTRINFO * new_attrinfo, int rk_index,
			 DB_VALUE * old_key, REPL_INFO * repl_info)
{
  OR_INDEX *index;
  DB_VALUE old_dbvalue, new_dbvalue, *new_key;
  char oldbuf[DBVAL_BUFSIZE + MAX_ALIGNMENT], newbuf[DBVAL_BUFSIZE + MAX_ALIGNMENT];
  TP_DOMAIN *key_domain = NULL;
  BTID btid;
  bool collect_old_key = (old_key == NULL);	/* the loop did not take the key, nor its writeset key */
  int error_code = NO_ERROR;

  if (rk_index == -1)
    {
      /* A foreign key action must not take the LSA of this update as the target of its own record. */
      LSA_SET_NULL (&LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p))->repl_insert_lsa);
      if (repl_info != NULL)
	{
	  repl_info->need_replication = false;
	}
      return NO_ERROR;
    }

  index = &old_attrinfo->last_classrepr->indexes[rk_index];
  db_make_null (&old_dbvalue);
  db_make_null (&new_dbvalue);

  if (old_key == NULL)
    {
      /* a key of several columns is read from the record */
      if (new_attrinfo == NULL && index->n_atts == 1)
	{
	  error_code = heap_attrinfo_read_dbvalues (thread_p, oid, old_recdes, old_attrinfo);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      old_key =
	heap_attrvalue_get_key (thread_p, rk_index, old_attrinfo, old_recdes, &btid, &old_dbvalue,
				PTR_ALIGN (oldbuf, MAX_ALIGNMENT), NULL, &key_domain);
      if (old_key == NULL)
	{
	  return ER_FAILED;
	}
      if (DB_VALUE_DOMAIN_TYPE (old_key) == DB_TYPE_MIDXKEY)
	{
	  /* the asc/desc properties in a midxkey of the log applier may be inaccurate: give it the index's domain */
	  old_key->data.midxkey.domain = key_domain;
	}
    }

  if (heap_recdes_contains_oos (new_recdes))
    {
      new_key = old_key;
      if (new_attrinfo != NULL)
	{
	  key_domain = NULL;
	  new_key =
	    heap_attrvalue_get_key (thread_p, rk_index, new_attrinfo, new_recdes, &btid, &new_dbvalue,
				    PTR_ALIGN (newbuf, MAX_ALIGNMENT), NULL, &key_domain);
	  if (new_key == NULL)
	    {
	      error_code = ER_FAILED;
	      goto end;
	    }
	  if (DB_VALUE_DOMAIN_TYPE (new_key) == DB_TYPE_MIDXKEY)
	    {
	      /* without its domain, or_pack_mem_value () packs no key */
	      new_key->data.midxkey.domain = key_domain;
	    }
	}
      error_code = locator_repl_log_oos_inserts (thread_p, class_oid, new_key, index);
      if (error_code != NO_ERROR)
	{
	  goto end;
	}
    }

  error_code =
    repl_log_insert (thread_p, class_oid, oid, LOG_REPLICATION_DATA, RVREPL_DATA_UPDATE, old_key, index,
		     (new_attrinfo != NULL ? new_attrinfo : old_attrinfo)->last_classrepr,
		     (REPL_INFO_TYPE) repl_info->repl_info_type);
  if (error_code == NO_ERROR && collect_old_key)
    {
      /* The loop did not take the replication key: the UPDATE changes none of its columns, so the old key is the key
       * of both rows. It also orders the other keys that the UPDATE leaves alone, since every change that gives them
       * to the row or takes them from it collects this key too. */
      error_code =
	locator_collect_wset_key (thread_p, repl_info->need_replication, old_attrinfo, rk_index, oid, old_key,
				  key_domain, "UPDATE", "OLD");
    }

end:
  pr_clear_value (&new_dbvalue);
  pr_clear_value (&old_dbvalue);
  return error_code;
}

/*
 * locator_update_index () - Update index entries
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   new_recdes(in): The new recdes object
 *   old_recdes(in): The old recdes object
 *   att_id(in): Updated attr id array
 *   n_att_id(in): Updated attr id array length
 *   oid(in): The identifier of old/new object
 *   class_oid(in): The class object identifier
 *   op_type(in):
 *   scan_cache(in):
 *   repl_info(in/out): replication info, set need_replication to false when
 *                      no primary is found
 *
 * Note: Update the index entries of the given object.
 */
int
locator_update_index (THREAD_ENTRY * thread_p, RECDES * new_recdes, RECDES * old_recdes, ATTR_ID * att_id, int n_att_id,
		      OID * oid, OID * class_oid, int op_type, HEAP_SCANCACHE * scan_cache, REPL_INFO * repl_info)
{
  HEAP_CACHE_ATTRINFO space_attrinfo[2];
  HEAP_CACHE_ATTRINFO *new_attrinfo = NULL;
  HEAP_CACHE_ATTRINFO *old_attrinfo = NULL;
  int new_num_found, old_num_found;
  BTID new_btid, old_btid;
  int rk_btid_index = -1;
  DB_VALUE *new_key = NULL, *old_key = NULL;
  DB_VALUE *repl_old_key = NULL;
  bool free_old_key = false;	/* repl_old_key was allocated with pr_make_ext_value () */
  DB_VALUE new_dbvalue, old_dbvalue;
  bool new_isnull, old_isnull;
  const PR_TYPE *pr_type;
  OR_INDEX *index = NULL;
  int i, num_btids, old_num_btids, unique_pk;
  bool found_btid;
  btree_unique_stats *unique_stat_info;
  HEAP_IDX_ELEMENTS_INFO new_idx_info;
  HEAP_IDX_ELEMENTS_INFO old_idx_info;
  char newbuf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_newbuf;
  char oldbuf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_oldbuf;
  DB_TYPE dbval_type;
  TP_DOMAIN *key_domain = NULL;
  int error_code;
  DB_LOGICAL ev_results[2];
  bool do_delete_only = false;
  bool do_insert_only = false;
  OID *inst_oids[2];
  RECDES *recs[2];
  bool same_key = true;
  int c = DB_UNK;
  bool use_mvcc = false;
  MVCC_REC_HEADER *p_mvcc_rec_header = NULL;
  /* TODO: MVCC_BTREE_DELETE_OBJECT is removed due to recovery issue regarding MVCCID. Must find a solution to recover
   * MVCC info on rollback (otherwise we will have inconsistencies regarding visibility). */
  /* MVCC_BTREE_OP_ARGUMENTS mvcc_args, *mvcc_args_p = NULL; */
  MVCCID mvccid;
/* temporary disable standalone optimization (non-mvcc insert/delete style).
 * Must be activated when dynamic heap is introduced */
/* #if defined(SERVER_MODE) */
  MVCC_REC_HEADER mvcc_rec_header[2];
/* #endif */
#if defined(ENABLE_SYSTEMTAP)
  char *classname = NULL;
  bool is_started = false;
#endif /* ENABLE_SYSTEMTAP */
  LOG_TDES *tdes;
  LOG_LSA preserved_repl_lsa;
  LOG_LSA preserved_repl_update_lsa;
  int tran_index;

  assert_release (class_oid != NULL);
  assert_release (!OID_ISNULL (class_oid));

  mvccid = MVCCID_NULL;

#if defined(SERVER_MODE)
  if (!mvcc_is_mvcc_disabled_class (class_oid))
    {
      use_mvcc = true;

      mvccid = logtb_get_current_mvccid (thread_p);
    }
#endif /* SERVER_MODE */

  LSA_SET_NULL (&preserved_repl_lsa);
  LSA_SET_NULL (&preserved_repl_update_lsa);

  db_make_null (&new_dbvalue);
  db_make_null (&old_dbvalue);

  aligned_newbuf = PTR_ALIGN (newbuf, MAX_ALIGNMENT);
  aligned_oldbuf = PTR_ALIGN (oldbuf, MAX_ALIGNMENT);

  new_num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &space_attrinfo[0], &new_idx_info);
  num_btids = new_idx_info.num_btids;
  if (new_num_found < 0)
    {
      return ER_FAILED;
    }
  new_attrinfo = &space_attrinfo[0];

  if (new_num_found > 0)
    {
      bool may_change_index = locator_update_may_change_index (new_attrinfo->last_classrepr, att_id, n_att_id);

      if (!may_change_index && !log_does_allow_replication ())
	{
	  if (repl_info != NULL)
	    {
	      repl_info->need_replication = false;
	    }
	  heap_attrinfo_end (thread_p, new_attrinfo);
	  return NO_ERROR;
	}

      error_code =
	locator_find_replication_key_index (thread_p, class_oid, new_attrinfo->last_classrepr, repl_info,
					    &rk_btid_index);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
      if (!may_change_index)
	{
	  /* only the replication record needs a key, and the old row has it */
	  error_code =
	    locator_repl_log_update (thread_p, class_oid, oid, old_recdes, new_recdes, new_attrinfo, NULL,
				     rk_btid_index, NULL, repl_info);
	  heap_attrinfo_end (thread_p, new_attrinfo);
	  return error_code;
	}
    }

  old_num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &space_attrinfo[1], &old_idx_info);
  old_num_btids = old_idx_info.num_btids;
  if (old_num_found < 0)
    {
      error_code = ER_FAILED;
      goto error;
    }
  old_attrinfo = &space_attrinfo[1];

  if (new_num_found != old_num_found)
    {
      if (new_num_found > 0)
	{
	  heap_attrinfo_end (thread_p, &space_attrinfo[0]);
	}
      if (old_num_found > 0)
	{
	  heap_attrinfo_end (thread_p, &space_attrinfo[1]);
	}
      return ER_FAILED;
    }

  if (new_num_found == 0)
    {
      /* No need to replicate this record since there is no primary key */
      if (repl_info != NULL)
	{
	  repl_info->need_replication = false;
	}

      return NO_ERROR;
    }

  /*
   * There are indices and the index attrinfo has been initialized
   * Indices must be updated when the indexed attributes have changed in value
   * Get the new and old values of key and update the index when
   * the keys are different
   */

  new_attrinfo = &space_attrinfo[0];
  old_attrinfo = &space_attrinfo[1];

  error_code = heap_attrinfo_read_dbvalues (thread_p, oid, new_recdes, new_attrinfo);
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  error_code = heap_attrinfo_read_dbvalues (thread_p, oid, old_recdes, old_attrinfo);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /*
   *  Ensure that we have the same number of indexes and
   *  get the number of B-tree IDs.
   */
  if (old_attrinfo->last_classrepr->n_indexes != new_attrinfo->last_classrepr->n_indexes)
    {
      error_code = ER_FAILED;
      goto error;
    }

#if defined(ENABLE_SYSTEMTAP)
  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR || classname == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      goto error;
    }
#endif /* ENABLE_SYSTEMTAP */

  for (i = 0; i < num_btids; i++)
    {
      index = &(new_attrinfo->last_classrepr->indexes[i]);
      /* an index with none of the updated attributes keeps its key, but the row may enter or leave its filter */
      found_btid = locator_index_has_attr (index, att_id, n_att_id);
      if (!found_btid && index->filter_predicate == NULL)
	{
	  continue;
	}

      do_delete_only = false;
      do_insert_only = false;
      if (index->filter_predicate)
	{
	  inst_oids[0] = inst_oids[1] = oid;
	  recs[0] = old_recdes;
	  recs[1] = new_recdes;
	  error_code =
	    locator_eval_filter_predicate (thread_p, &index->btid, index->filter_predicate, class_oid, inst_oids, 2,
					   recs, ev_results);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  if (ev_results[0] != V_TRUE)
	    {
	      if (ev_results[1] != V_TRUE)
		{
		  /* the old rec and the new rec does not satisfied the filter predicate */
		  continue;
		}
	      else
		{
		  /* the old rec does not satisfied the filter predicate */
		  /* the new rec satisfied the filter predicate */
		  do_insert_only = true;
		}
	    }
	  else
	    {
	      if (ev_results[1] != V_TRUE)
		{
		  /* the old rec satisfied the filter predicate the new rec does not satisfied the filter predicate */
		  do_delete_only = true;
		}
	      else
		{
		  if (found_btid == false)
		    {
		      /* the old rec satisfied the filter predicate the new rec satisfied the filter predicate the
		       * index does not contain updated attributes */
		      continue;
		    }
		  /* nothing to do - update operation */
		}
	    }
	}

      new_key =
	heap_attrvalue_get_key (thread_p, i, new_attrinfo, new_recdes, &new_btid, &new_dbvalue, aligned_newbuf, NULL,
				NULL);
      old_key =
	heap_attrvalue_get_key (thread_p, i, old_attrinfo, old_recdes, &old_btid, &old_dbvalue, aligned_oldbuf, NULL,
				&key_domain);

      if ((new_key == NULL) || (old_key == NULL))
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      dbval_type = DB_VALUE_DOMAIN_TYPE (old_key);
      if (DB_VALUE_DOMAIN_TYPE (new_key) != dbval_type)
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      if (scan_cache == NULL)
	{
	  unique_stat_info = NULL;
	}
      else
	{
	  if (op_type == MULTI_ROW_UPDATE || op_type == MULTI_ROW_INSERT || op_type == MULTI_ROW_DELETE)
	    {
	      assert (scan_cache->m_index_stats != NULL);
	      unique_stat_info = &scan_cache->m_index_stats->get_stats_of (index->btid);
	    }
	  else
	    {
	      unique_stat_info = NULL;
	    }
	}

      new_isnull = db_value_is_null (new_key);
      old_isnull = db_value_is_null (old_key);
      pr_type = pr_type_from_id (dbval_type);
      if (pr_type == NULL)
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      assert (key_domain != NULL);
      if (pr_type->id == DB_TYPE_MIDXKEY)
	{
	  assert (TP_DOMAIN_TYPE (key_domain) == DB_TYPE_MIDXKEY);
	  new_key->data.midxkey.domain = old_key->data.midxkey.domain = key_domain;
	}
      else
	{
	  assert (old_isnull || TP_ARE_COMPARABLE_KEY_TYPES (TP_DOMAIN_TYPE (key_domain), pr_type->id));
	}

      same_key = true;		/* init */
      if ((new_isnull && !old_isnull) || (old_isnull && !new_isnull))
	{
	  same_key = false;
	}
      else
	{
	  if (!(new_isnull && old_isnull))
	    {
	      c = btree_compare_key (old_key, new_key, key_domain, 0, 1, NULL);

	      if (c == DB_UNK)
		{
		  assert (er_errid () != NO_ERROR);
		  error_code = er_errid ();
		  goto error;
		}

	      if (c != DB_EQ)
		{
		  same_key = false;
		}
	    }
	}

      unique_pk = 0;
      if (index->type == BTREE_UNIQUE || index->type == BTREE_REVERSE_UNIQUE)
	{
	  unique_pk = BTREE_CONSTRAINT_UNIQUE;
	}
      else if (index->type == BTREE_PRIMARY_KEY)
	{
	  unique_pk = BTREE_CONSTRAINT_UNIQUE | BTREE_CONSTRAINT_PRIMARY_KEY;
	}

      /* Collect both old and new keys without relying on UPDATE key-comparison equivalence. */
      error_code = locator_collect_wset_update_keys (thread_p, repl_info != NULL && repl_info->need_replication,
						     old_attrinfo, new_attrinfo, i, oid, old_key, new_key, key_domain);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

#if defined(ENABLE_SYSTEMTAP)
      CUBRID_IDX_UPDATE_START (classname, index->btname);
      is_started = true;
#endif /* ENABLE_SYSTEMTAP */

      if (!same_key || do_delete_only || do_insert_only)
	{
	  if (i < 1 || !locator_was_index_already_applied (new_attrinfo, &index->btid, i))
	    {
	      if (mvccid != MVCCID_NULL)
		{
		  btree_set_mvcc_header_ids_for_update (thread_p, do_delete_only, do_insert_only, &mvccid,
							mvcc_rec_header);
		  p_mvcc_rec_header = mvcc_rec_header;
		}

	      unique_pk = 0;
	      if (index->type == BTREE_UNIQUE || index->type == BTREE_REVERSE_UNIQUE)
		{
		  unique_pk = BTREE_CONSTRAINT_UNIQUE;
		}
	      else if (index->type == BTREE_PRIMARY_KEY)
		{
		  unique_pk = BTREE_CONSTRAINT_UNIQUE | BTREE_CONSTRAINT_PRIMARY_KEY;
		}

	      if (do_delete_only)
		{
		  if (index->index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
		    {
		      error_code =
			btree_online_index_dispatcher (thread_p, &index->btid, old_key, class_oid, oid, unique_pk,
						       BTREE_OP_ONLINE_INDEX_TRAN_DELETE, NULL);
		      if (error_code != NO_ERROR)
			{
			  ASSERT_ERROR ();
			  goto error;
			}
		    }
		  else
		    {		/* Not online index. */
		      if (use_mvcc)
			{
			  /* in MVCC logical deletion means MVCC DEL_ID insertion */
			  error_code =
			    btree_mvcc_delete (thread_p, &old_btid, old_key, class_oid, oid, op_type, unique_stat_info,
					       &unique_pk, p_mvcc_rec_header);
			  if (error_code != NO_ERROR)
			    {
			      assert (er_errid () != NO_ERROR);
			      goto error;
			    }
			}
		      else
			{
			  error_code =
			    btree_physical_delete (thread_p, &old_btid, old_key, oid, class_oid, &unique_pk, op_type,
						   unique_stat_info);
			  if (error_code != NO_ERROR)
			    {
			      ASSERT_ERROR ();
			      goto error;
			    }
			}
		    }
		}
	      else
		{
		  /* in MVCC - update index key means insert index key */
		  if (do_insert_only == true)
		    {
		      if (index->index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
			{
			  /* Online index loading on current index. */
			  error_code =
			    btree_online_index_dispatcher (thread_p, &index->btid, new_key, class_oid, oid,
							   unique_pk, BTREE_OP_ONLINE_INDEX_TRAN_INSERT, NULL);
			}
		      else
			{
			  error_code =
			    btree_insert (thread_p, &old_btid, new_key, class_oid, oid, op_type, unique_stat_info,
					  &unique_pk, p_mvcc_rec_header);
			}

		      if (error_code != NO_ERROR)
			{
			  ASSERT_ERROR ();
			  goto error;
			}
		    }
		  else
		    {
		      if (index->index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
			{
			  /* Online index loading on current index. */
			  /* This translates into a delete of the old key and an insert of the new key. */

			  /* Delete old key. */
			  error_code =
			    btree_online_index_dispatcher (thread_p, &index->btid, old_key, class_oid, oid,
							   unique_pk, BTREE_OP_ONLINE_INDEX_TRAN_DELETE, NULL);
			  if (error_code != NO_ERROR)
			    {
			      goto error;
			    }

			  /* Insert new key. */
			  error_code =
			    btree_online_index_dispatcher (thread_p, &index->btid, new_key, class_oid, oid,
							   unique_pk, BTREE_OP_ONLINE_INDEX_TRAN_INSERT, NULL);
			}
		      else
			{
			  error_code =
			    btree_update (thread_p, &old_btid, old_key, new_key, class_oid, oid, op_type,
					  unique_stat_info, &unique_pk, p_mvcc_rec_header);

			  if (error_code != NO_ERROR)
			    {
			      goto error;
			    }
			}
		    }
		}
	    }

#if defined(ENABLE_SYSTEMTAP)
	  CUBRID_IDX_UPDATE_END (classname, index->btname, 0);
#endif /* ENABLE_SYSTEMTAP */

	  if (!locator_Dont_check_foreign_key && !same_key && index->type == BTREE_PRIMARY_KEY && index->fk)
	    {
	      assert (do_insert_only == false && do_delete_only == false);

	      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	      tdes = LOG_FIND_TDES (tran_index);

/* *INDENT-OFF* */
              /* Child record preparation and replication own separate publication state. Swap the whole queue
               * so its consumed-head position remains paired with the suspended parent's OOS references. */
              decltype (thread_p->oos_oids) preserved_oos_oids (thread_p->oos_oids.get_heap_id ());
              decltype (thread_p->oos_attrids) preserved_oos_attrids (thread_p->oos_attrids.get_heap_id ());
              decltype (thread_p->oos_is_internal_lob) preserved_oos_is_internal_lob (
                  thread_p->oos_is_internal_lob.get_heap_id ());
              LOG_LSA_QUEUE preserved_oos_insert_lsa_queue;
              preserved_oos_oids.swap (thread_p->oos_oids);
              preserved_oos_attrids.swap (thread_p->oos_attrids);
              preserved_oos_is_internal_lob.swap (thread_p->oos_is_internal_lob);
              std::swap (preserved_oos_insert_lsa_queue, tdes->oos_insert_lsa_queue);
/* *INDENT-ON* */

	      if (rk_btid_index == i)
		{
		  /*
		   * save lsa before it is overwritten by FK action. repl_update_lsa already holds this row's
		   * heap update, since locator_update_force () updates the heap first; a child update by the
		   * action overwrites it.
		   */
		  LSA_COPY (&preserved_repl_lsa, &tdes->repl_insert_lsa);
		  LSA_SET_NULL (&tdes->repl_insert_lsa);
		  LSA_COPY (&preserved_repl_update_lsa, &tdes->repl_update_lsa);
		}

	      /* The old key is already delete-marked: see locator_add_or_remove_index_internal () for the order. */
	      error_code = locator_check_primary_key_update (thread_p, index, old_key, oid, new_recdes);

/* *INDENT-OFF* */
              /* Restore the outer owner before either success or error cleanup. Child containers are released
               * with these locals after the swap; they must never become the parent's replication input. */
              preserved_oos_oids.swap (thread_p->oos_oids);
              preserved_oos_attrids.swap (thread_p->oos_attrids);
              preserved_oos_is_internal_lob.swap (thread_p->oos_is_internal_lob);
              std::swap (preserved_oos_insert_lsa_queue, tdes->oos_insert_lsa_queue);
/* *INDENT-ON* */

	      if (rk_btid_index == i)
		{
		  /* restore repl_insert_lsa and repl_update_lsa */
		  assert (error_code != NO_ERROR || LSA_ISNULL (&tdes->repl_insert_lsa));
		  LSA_COPY (&tdes->repl_insert_lsa, &preserved_repl_lsa);
		  LSA_COPY (&tdes->repl_update_lsa, &preserved_repl_update_lsa);
		}

	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }
	}

      if (rk_btid_index == i && repl_old_key == NULL)
	{
	  repl_old_key = pr_make_ext_value ();
	  free_old_key = (repl_old_key != NULL);
	  error_code = pr_clone_value (old_key, repl_old_key);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	}

      if (new_key == &new_dbvalue)
	{
	  pr_clear_value (&new_dbvalue);
	  new_key = NULL;
	}
      if (old_key == &old_dbvalue)
	{
	  pr_clear_value (&old_dbvalue);
	  old_key = NULL;
	}
    }

  error_code =
    locator_repl_log_update (thread_p, class_oid, oid, old_recdes, new_recdes, old_attrinfo, new_attrinfo,
			     rk_btid_index, repl_old_key, repl_info);
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  if (free_old_key)
    {
      pr_free_ext_value (repl_old_key);
      repl_old_key = NULL;
      free_old_key = false;
    }

  heap_attrinfo_end (thread_p, new_attrinfo);
  heap_attrinfo_end (thread_p, old_attrinfo);

#if defined(ENABLE_SYSTEMTAP)
  if (classname != NULL)
    {
      shmem_free_and_init (classname);
    }
#endif /* ENABLE_SYSTEMTAP */

  return error_code;

error:

  if (new_key == &new_dbvalue)
    {
      pr_clear_value (&new_dbvalue);
      new_key = NULL;
    }
  if (old_key == &old_dbvalue)
    {
      pr_clear_value (&old_dbvalue);
      old_key = NULL;
    }

  /* repl_old_key was allocated here only when free_old_key is set; otherwise it points at old_dbvalue or into
   * old_attrinfo, which are released like on the normal path */
  if (free_old_key)
    {
      pr_free_ext_value (repl_old_key);
    }
  else if (repl_old_key == &old_dbvalue)
    {
      pr_clear_value (&old_dbvalue);
    }

  /* Deallocate any index_list .. if any */

  if (new_attrinfo != NULL)
    {
      heap_attrinfo_end (thread_p, new_attrinfo);
    }

  if (old_attrinfo != NULL)
    {
      heap_attrinfo_end (thread_p, old_attrinfo);
    }

#if defined(ENABLE_SYSTEMTAP)
  if (is_started == true)
    {
      CUBRID_IDX_UPDATE_END (classname, index->btname, 1);
    }
  if (classname != NULL)
    {
      shmem_free_and_init (classname);
    }
#endif /* ENABLE_SYSTEMTAP */

  return error_code;
}

/*
 * xlocator_remove_class_from_index () - Removes class instances from the B-tree
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   class_oid(in): The class object identifier
 *   btid(in): B-tree ID
 *   hfid(in): Heap ID
 *
 * Note: This function searches for instances belonging to the passes
 *      class OID and removes the ones found.  This function is used to
 *      remove a class from a spanning B-tree such as a UNIQUE.
 */
int
xlocator_remove_class_from_index (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid, HFID * hfid)
{
  HEAP_CACHE_ATTRINFO index_attrinfo;
  HEAP_SCANCACHE scan_cache;
  OID inst_oid, *p_inst_oid = &inst_oid;
  int key_index, i, num_btids, num_found, dummy_unique, key_found;
  RECDES copy_rec, *p_copy_rec = &copy_rec;
  BTID inst_btid;
  DB_VALUE dbvalue;
  DB_VALUE *dbvalue_ptr = NULL;
  SCAN_CODE scan;
  char *new_area;
  btree_unique_stats unique_info;
  HEAP_IDX_ELEMENTS_INFO idx_info;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf;
  int error_code = NO_ERROR;
  OR_INDEX *index = NULL;
  DB_LOGICAL ev_res = V_UNKNOWN;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;

  if (class_oid != NULL && !OID_IS_ROOTOID (class_oid))
    {
      mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
      if (mvcc_snapshot == NULL)
	{
	  error_code = er_errid ();
	  return (error_code == NO_ERROR ? ER_FAILED : error_code);
	}
    }

  db_make_null (&dbvalue);

  aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);

  /* allocate memory space for copying an instance image. */
  copy_rec.area_size = DB_PAGESIZE;
  copy_rec.data = (char *) db_private_alloc (thread_p, copy_rec.area_size);
  if (copy_rec.data == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (copy_rec.area_size));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* Start a scan cursor */
  error_code = heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, false, mvcc_snapshot);
  if (error_code != NO_ERROR)
    {
      db_private_free_and_init (thread_p, copy_rec.data);
      return error_code;
    }

  /*
   *  Populate the index_attrinfo structure.
   *  Return the number of indexed attributes found.
   */
  num_found = heap_attrinfo_start_with_index (thread_p, class_oid, NULL, &index_attrinfo, &idx_info);
  num_btids = idx_info.num_btids;
  if (num_found < 1)
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
      db_private_free_and_init (thread_p, copy_rec.data);
      return ER_FAILED;
    }

  /* Loop over each instance of the class found in the heap */
  inst_oid.volid = hfid->vfid.volid;
  inst_oid.pageid = NULL_PAGEID;
  inst_oid.slotid = NULL_SLOTID;
  key_found = false;
  key_index = 0;

  while (true)
    {
      if (dbvalue_ptr == &dbvalue)
	{
	  pr_clear_value (&dbvalue);
	  dbvalue_ptr = NULL;
	}

      scan =
	heap_next (thread_p, hfid, class_oid, &inst_oid, &copy_rec, &scan_cache, COPY,
		   HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
      if (scan != S_SUCCESS)
	{
	  if (scan == S_ERROR)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      goto error;
	    }
	  if (scan != S_DOESNT_FIT)
	    {
	      break;
	    }

	  new_area = (char *) db_private_realloc (thread_p, copy_rec.data, -(copy_rec.length));
	  if (new_area == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (-(copy_rec.length)));
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto error;
	    }
	  copy_rec.area_size = -copy_rec.length;
	  copy_rec.data = new_area;
	  continue;
	}

      error_code = heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &copy_rec, &index_attrinfo);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      /* Find the correct key by matching the BTID */
      if (key_found == false)
	{
	  for (i = 0; i < num_btids; i++)
	    {
	      if (dbvalue_ptr == &dbvalue)
		{
		  pr_clear_value (&dbvalue);
		  dbvalue_ptr = NULL;
		}

	      dbvalue_ptr =
		heap_attrvalue_get_key (thread_p, i, &index_attrinfo, &copy_rec, &inst_btid, &dbvalue, aligned_buf,
					NULL, NULL);
	      if (dbvalue_ptr == NULL)
		{
		  continue;
		}

	      if (BTID_IS_EQUAL (btid, &inst_btid))
		{
		  key_found = true;
		  key_index = i;
		  index = &(index_attrinfo.last_classrepr->indexes[key_index]);
		  break;
		}
	    }
	}
      /*
       * We already know the correct BTID index (key_index) so just use it
       * to retrieve the key
       */
      else
	{
	  dbvalue_ptr =
	    heap_attrvalue_get_key (thread_p, key_index, &index_attrinfo, &copy_rec, &inst_btid, &dbvalue, aligned_buf,
				    NULL, NULL);
	}

      /* Delete the instance from the B-tree */
      if (key_found == false || dbvalue_ptr == NULL)
	{
	  error_code = ER_FAILED;
	  goto error;
	}

      assert (index != NULL);
      if (index->filter_predicate)
	{
	  error_code =
	    locator_eval_filter_predicate (thread_p, &index->btid, index->filter_predicate, class_oid, &p_inst_oid, 1,
					   &p_copy_rec, &ev_res);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }

	  if (ev_res != V_TRUE)
	    {
	      continue;
	    }
	}

      error_code =
	btree_physical_delete (thread_p, btid, dbvalue_ptr, &inst_oid, class_oid, &dummy_unique, MULTI_ROW_DELETE,
			       &unique_info);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error;
	}
    }

  error_code = logtb_tran_update_unique_stats (thread_p, *btid, unique_info, true);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  error_code = heap_scancache_end (thread_p, &scan_cache);
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  heap_attrinfo_end (thread_p, &index_attrinfo);

end:
  if (copy_rec.data != NULL)
    {
      db_private_free_and_init (thread_p, copy_rec.data);
    }

  if (dbvalue_ptr == &dbvalue)
    {
      pr_clear_value (dbvalue_ptr);
      dbvalue_ptr = NULL;
    }

  return error_code;

error:

  (void) heap_scancache_end (thread_p, &scan_cache);
  heap_attrinfo_end (thread_p, &index_attrinfo);

  goto end;
}

/*
 * locator_notify_decache  () - Notify of a decache
 *
 * return:
 *
 *   class_oid(in):
 *   oid(in): Oid to decache
 *   notify_area(in): Information used for notification purposes
 *
 * Note: Add an entry in the fetch area with respect to decaching an
 *              object at the workspace.
 */
static bool
locator_notify_decache (const OID * class_oid, const OID * oid, void *notify_area)
{
  LC_COPYAREA_DESC *notify;
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  int i;

  /* safe guard. oid must be not null. */
  if (OID_ISNULL (oid))
    {
      assert (false);
      return true;
    }

  notify = (LC_COPYAREA_DESC *) notify_area;
  if (notify->recdes->area_size <= SSIZEOF (**notify->obj))
    {
      return false;
    }

  /*
   * Make sure that the object is not already part of the notification area
   */
  obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (notify->mobjs);
  obj = LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj);
  for (i = 0; i < notify->mobjs->num_objs; i++)
    {
      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
      if (OID_EQ (&obj->oid, oid))
	{
	  /* The object is already in the notification/fetch area */
	  obj->operation = LC_FETCH_DECACHE_LOCK;
	  return true;
	}
    }
  /*
   * The object was not part of the notification/fetch area
   */
  notify->mobjs->num_objs++;
  COPY_OID (&((*notify->obj)->class_oid), class_oid);
  COPY_OID (&((*notify->obj)->oid), oid);
  (*notify->obj)->flag = 0;
  (*notify->obj)->hfid = NULL_HFID;
  (*notify->obj)->length = -1;
  (*notify->obj)->operation = LC_FETCH_DECACHE_LOCK;

  (*notify->obj)->offset = -1;
  *notify->obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (*notify->obj);
  notify->recdes->area_size -= sizeof (**notify->obj);

  return true;
}

/*
 * xlocator_notify_isolation_incons () - Synchronize possible inconsistencies related
 *                                  to non two phase locking
 *
 * return:
 *
 *   synch_area(in): Pointer to area where the name of the objects are placed.
 *
 * Note: Notify all inconsistencies related to the transaction
 *              isolation level.
 */
bool
xlocator_notify_isolation_incons (THREAD_ENTRY * thread_p, LC_COPYAREA ** synch_area)
{
  LC_COPYAREA_DESC prefetch_des;	/* Descriptor for decache of objects related to transaction isolation level */
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for insertion */
  int offset;			/* Place to store next object in area */
  bool more_synch = false;

  *synch_area = locator_allocate_copy_area_by_length (DB_PAGESIZE);
  if (*synch_area == NULL)
    {
      return false;
    }

  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (*synch_area);
  LC_RECDES_IN_COPYAREA (*synch_area, &recdes);
  obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
  mobjs->num_objs = 0;
  offset = 0;

  prefetch_des.mobjs = mobjs;
  prefetch_des.obj = &obj;
  prefetch_des.offset = &offset;
  prefetch_des.recdes = &recdes;
  lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
  if (mobjs->num_objs == 0)
    {
      /*
       * Don't need to notify of any client workspace lock decaches
       * (i.e., possible object inconsistencies).
       */
      locator_free_copy_area (*synch_area);
      *synch_area = NULL;
    }
  else if (recdes.area_size >= SSIZEOF (*obj))
    {
      more_synch = true;
    }

  return more_synch;
}

static DISK_ISVALID
locator_repair_btree_by_insert (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid, DB_VALUE * key, OID * inst_oid)
{
  DISK_ISVALID isvalid = DISK_INVALID;
#if defined(SERVER_MODE)
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#endif /* SERVER_MODE */

  if (lock_object (thread_p, inst_oid, class_oid, X_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
    {
      return DISK_INVALID;
    }

  log_sysop_start (thread_p);

  if (btree_insert (thread_p, btid, key, class_oid, inst_oid, SINGLE_ROW_INSERT, NULL, NULL, NULL) == NO_ERROR)
    {
      isvalid = DISK_VALID;
      log_sysop_commit (thread_p);
    }
  else
    {
      ASSERT_ERROR ();
      log_sysop_abort (thread_p);
    }

#if defined(SERVER_MODE)
  lock_remove_all_inst_locks (thread_p, tran_index, class_oid, X_LOCK);
#endif /* SERVER_MODE */

  return isvalid;
}

static DISK_ISVALID
locator_repair_btree_by_delete (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid, OID * inst_oid)
{
  DB_VALUE key;
  bool clear_key = false;
  int dummy_unique;
  DISK_ISVALID isvalid = DISK_INVALID;
#if defined(SERVER_MODE)
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#endif /* SERVER_MODE */

  btree_init_temp_key_value (&clear_key, &key);

  if (btree_find_key (thread_p, btid, inst_oid, &key, &clear_key) != DISK_VALID)
    {
      return DISK_INVALID;
    }

  if (lock_object (thread_p, inst_oid, class_oid, X_LOCK, LK_UNCOND_LOCK) == LK_GRANTED)
    {
      log_sysop_start (thread_p);

      if (btree_physical_delete (thread_p, btid, &key, inst_oid, class_oid, &dummy_unique, SINGLE_ROW_DELETE, NULL) ==
	  NO_ERROR)
	{
	  isvalid = DISK_VALID;
	  log_sysop_commit (thread_p);
	}
      else
	{
	  ASSERT_ERROR ();
	  log_sysop_abort (thread_p);
	}

#if defined(SERVER_MODE)
      lock_remove_all_inst_locks (thread_p, tran_index, class_oid, X_LOCK);
#endif /* SERVER_MODE */
    }

  if (clear_key)
    {
      pr_clear_value (&key);
    }

  return isvalid;
}

/*
 * locator_check_btree_entries () - Check consistency of btree entries and heap
 *
 * return: valid
 *
 *   btid(in): Btree identifier
 *   hfid(in): Heap identfier of the instances of class that are indexed
 *   class_oid(in): The class identifier
 *   n_attr_ids(in):  Number of attribute ids (size of the array).
 *   attr_ids(in): Attribute ID array.
 *   btname(in) :
 *   repair(in):
 *
 * Note: Check the consistency of the btree entries against the
 *              instances stored on heap and vive versa.
 */
DISK_ISVALID
locator_check_btree_entries (THREAD_ENTRY * thread_p, BTID * btid, HFID * hfid, OID * class_oid, int n_attr_ids,
			     ATTR_ID * attr_ids, int *atts_prefix_length, const char *btname, bool repair)
{
  DISK_ISVALID isvalid = DISK_VALID;
  DISK_ISVALID isallvalid = DISK_VALID;
  OID inst_oid, *p_inst_oid = &inst_oid;
  RECDES record = RECDES_INITIALIZER, *recordp = &record;	/* Record descriptor for copying object */
  SCAN_CODE scan;
  HEAP_SCANCACHE scan_cache;
  BTREE_CHECKSCAN bt_checkscan;
  BTREE_SCAN bt_scan;
  HEAP_CACHE_ATTRINFO attr_info;
  int num_btree_oids = 0;
  int num_heap_oids = 0;
  int oid_cnt;
  OID *oid_area = NULL;
  INDX_SCAN_ID isid;
  BTREE_ISCAN_OID_LIST oid_list;
  int i;
  DB_VALUE dbvalue;
  DB_VALUE *key = NULL;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf;
  char *classname = NULL;
  KEY_VAL_RANGE key_val_range;
  int index_id;
  OR_INDEX *index = NULL;
  DB_LOGICAL ev_res = V_UNKNOWN;
  OR_CLASSREP *classrepr = NULL;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
  BTID btid_info;
#if defined(SERVER_MODE)
  int tran_index;
#endif /* SERVER_MODE */
  bool is_scancache_started = false;
  bool is_attrinfo_started = false;
  bool is_bt_checkscan_started = false;
  bool is_heap_counted = true;	/* Step 1 counted every object of the heap that the index must hold */
  bool is_btree_counted = true;	/* Step 2 counted every object of the index */

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      return DISK_ERROR;
    }
  db_make_null (&dbvalue);

  aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);

#if defined(SERVER_MODE)
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#endif /* SERVER_MODE */

  scan_init_index_scan (&isid, NULL, mvcc_snapshot);

  /* Start a scan cursor and a class attribute information */
  if (heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, false, mvcc_snapshot) != NO_ERROR)
    {
      return DISK_ERROR;
    }
  is_scancache_started = true;

  if (heap_attrinfo_start (thread_p, class_oid, n_attr_ids, attr_ids, &attr_info) != NO_ERROR)
    {
      goto error;
    }
  is_attrinfo_started = true;

  classrepr = attr_info.last_classrepr;
  if (classrepr == NULL)
    {
      goto error;
    }
  index_id = -1;
  for (i = 0; i < classrepr->n_indexes; i++)
    {
      if (BTID_IS_EQUAL (&(classrepr->indexes[i].btid), btid))
	{
	  index_id = i;
	  break;
	}
    }
  assert (index_id != -1);

  index = &(attr_info.last_classrepr->indexes[index_id]);
  assert (index != NULL);

  /*
   * Step 1) From Heap to B+tree
   */

  /* start a check-scan on index */
  if (btree_keyoid_checkscan_start (thread_p, btid, &bt_checkscan) != NO_ERROR)
    {
      goto error;
    }
  is_bt_checkscan_started = true;

  inst_oid.volid = hfid->vfid.volid;
  inst_oid.pageid = NULL_PAGEID;
  inst_oid.slotid = NULL_SLOTID;

  while ((scan = heap_next (thread_p, hfid, class_oid, &inst_oid, &record, &scan_cache, COPY,
			    HEAP_RECDES_DONT_CONSUME_RAW_BYTES)) == S_SUCCESS)
    {
      num_heap_oids++;

      if (index->filter_predicate)
	{
	  if (locator_eval_filter_predicate (thread_p, &index->btid, index->filter_predicate, class_oid, &p_inst_oid, 1,
					     &recordp, &ev_res) != NO_ERROR)
	    {
	      /* Whether the index must hold the object is unknown, so num_heap_oids is not exact and the object is not
	       * checked. */
	      is_heap_counted = false;
	      if (isallvalid != DISK_INVALID)
		{
		  isallvalid = DISK_ERROR;
		}
	      continue;
	    }
	  else if (ev_res != V_TRUE)
	    {
	      /*
	       * To exclude the heap OID of which record cannot satisfy the
	       * conditions of the index filter predicate.
	       */
	      num_heap_oids--;
	      continue;
	    }
	}

      /* Make sure that the index entry exist */
      if ((n_attr_ids == 1 && heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &record, &attr_info) != NO_ERROR)
	  || (key = heap_attrvalue_get_key (thread_p, index_id, &attr_info, &record, &btid_info, &dbvalue, aligned_buf,
					    NULL, NULL)) == NULL)
	{
	  if (isallvalid != DISK_INVALID)
	    {
	      isallvalid = DISK_ERROR;
	    }
	}
      else
	{
	  assert (key != NULL);

	  if (db_value_is_null (key) || btree_multicol_key_is_null (key))
	    {
	      /* Do not check the btree since unbound values are not recorded */
	      num_heap_oids--;
	    }
	  else
	    {
	      isvalid = btree_keyoid_checkscan_check (thread_p, &bt_checkscan, class_oid, key, &inst_oid);

	      if (er_errid () == ER_INTERRUPTED)
		{
		  /* in case of user interrupt */
		  goto error;
		}

	      if (isvalid == DISK_ERROR)
		{
		  /* The pair could not be checked. Go on with the other objects, but do not report the index
		   * consistent. */
		  if (isallvalid != DISK_INVALID)
		    {
		      isallvalid = DISK_ERROR;
		    }
		}
	      else if (isvalid == DISK_INVALID)
		{
		  if (repair)
		    {
		      isvalid = locator_repair_btree_by_insert (thread_p, class_oid, btid, key, &inst_oid);
		    }

		  if (isvalid == DISK_INVALID)
		    {
		      char *key_dmp;

		      key_dmp = pr_valstring (key);

		      if (!OID_ISNULL (class_oid))
			{
			  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
			    {
			      /* ignore */
			      er_clear ();
			    }
			}

		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE1, 12,
			      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*",
			      class_oid->volid, class_oid->pageid, class_oid->slotid, (key_dmp) ? key_dmp : "_NULL_KEY",
			      inst_oid.volid, inst_oid.pageid, inst_oid.slotid, btid->vfid.volid, btid->vfid.fileid,
			      btid->root_pageid);

		      if (key_dmp)
			{
			  db_private_free (thread_p, key_dmp);
			}

		      if (classname)
			{
			  shmem_free_and_init (classname);
			}

		      if (isallvalid != DISK_INVALID)
			{
			  isallvalid = isvalid;
			}
		    }
		}
	    }
	}

      if (key == &dbvalue)
	{
	  pr_clear_value (key);
	  key = NULL;
	}
    }

  if (scan != S_END)
    {
      if (er_errid () == ER_INTERRUPTED)
	{
	  /* in case of user interrupt */
	  goto error;
	}

      /* The heap scan stopped early, so num_heap_oids is not the number of objects of the heap. */
      is_heap_counted = false;
      if (isallvalid != DISK_INVALID)
	{
	  isallvalid = DISK_ERROR;
	}
    }

  /* close the index check-scan */
  btree_keyoid_checkscan_end (thread_p, &bt_checkscan);
  is_bt_checkscan_started = false;

  /* Finish scan cursor and class attribute cache information */
  heap_attrinfo_end (thread_p, &attr_info);
  is_attrinfo_started = false;

  /*
   * Step 2) From B+tree to Heap
   */

  BTREE_INIT_SCAN (&bt_scan);

  isid.oid_list = &oid_list;
  isid.oid_list->oid_cnt = 0;
  isid.oid_list->oidp = (OID *) shmem_alloc_unlimited (SHMEM_ID_SCAN_OID_POOL, ISCAN_OID_BUFFER_CAPACITY);
  if (isid.oid_list->oidp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) ISCAN_OID_BUFFER_SIZE);

      isallvalid = DISK_ERROR;
      goto error;
    }
  isid.oid_list->capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
  isid.oid_list->max_oid_cnt = isid.oid_list->capacity;
  isid.oid_list->next_list = NULL;
  isid.indx_info = NULL;

  /* alloc index key copy_buf */
  isid.copy_buf = (char *) db_private_alloc (thread_p, DBVAL_BUFSIZE);
  if (isid.copy_buf == NULL)
    {
      isallvalid = DISK_ERROR;
      goto error;
    }
  isid.copy_buf_len = DBVAL_BUFSIZE;
  memset ((void *) (&(isid.indx_cov)), 0, sizeof (INDX_COV));
  memset ((void *) (&(isid.multi_range_opt)), 0, sizeof (MULTI_RANGE_OPT));

  scan_init_iss (&isid);

  if (heap_scancache_start (thread_p, &isid.scan_cache, hfid, class_oid, true, mvcc_snapshot) != NO_ERROR)
    {
      isallvalid = DISK_ERROR;
      goto error;
    }

  isid.check_not_vacuumed = true;
  db_make_null (&key_val_range.key1);
  db_make_null (&key_val_range.key2);
  key_val_range.range = INF_INF;
  key_val_range.num_index_term = 0;
  do
    {
      /* search index */
      if (btree_prepare_bts (thread_p, &bt_scan, btid, &isid, &key_val_range, NULL, class_oid, NULL, NULL, false, NULL)
	  != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  is_btree_counted = false;
	  break;
	}
      if (btree_range_scan (thread_p, &bt_scan, btree_range_scan_select_visible_oids) != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  is_btree_counted = false;
	  break;
	}
      oid_cnt = bt_scan.n_oids_read_last_iteration;
      if (oid_cnt < 0)
	{
	  assert (false);
	  is_btree_counted = false;
	  break;
	}
      oid_area = isid.oid_list->oidp;
      num_btree_oids += oid_cnt;
      for (i = 0; i < oid_cnt; i++)
	{
	  if (!heap_does_exist (thread_p, class_oid, &oid_area[i]))
	    {
	      isvalid = DISK_INVALID;

	      if (repair)
		{
		  /* don't care about filter predicate here since we are sure that oid_area[i] is contained in tree,
		   * the keys has been already S_LOCK-ed. */
		  isvalid = locator_repair_btree_by_delete (thread_p, class_oid, btid, &oid_area[i]);
		}

	      if (isvalid == DISK_VALID)
		{
		  num_btree_oids--;
		}
	      else
		{
		  if (!OID_ISNULL (class_oid))
		    {
		      if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
			{
			  /* ignore */
			  er_clear ();
			}
		    }

		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE2, 11,
			  (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*",
			  class_oid->volid, class_oid->pageid, class_oid->slotid, oid_area[i].volid, oid_area[i].pageid,
			  oid_area[i].slotid, btid->vfid.volid, btid->vfid.fileid, btid->root_pageid);

		  if (classname)
		    {
		      shmem_free_and_init (classname);
		    }

		  isallvalid = DISK_INVALID;
		}
	    }
	}

    }
  while (!BTREE_END_OF_SCAN (&bt_scan));

  if (heap_scancache_end (thread_p, &isid.scan_cache) != NO_ERROR)
    {
      isallvalid = DISK_INVALID;
    }

  if (!is_heap_counted || !is_btree_counted)
    {
      /* A scan stopped early (an interrupt or an error), or the filter predicate of an object could not be
       * evaluated, so the counts cannot be compared and the index is not reported consistent. */
      if (isallvalid != DISK_INVALID)
	{
	  isallvalid = DISK_ERROR;
	}
    }
  else if (num_heap_oids != num_btree_oids)
    {
      if (!OID_ISNULL (class_oid))
	{
	  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE3, 10,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid, num_heap_oids, num_btree_oids, btid->vfid.volid, btid->vfid.fileid,
	      btid->root_pageid);

      if (classname)
	{
	  shmem_free_and_init (classname);
	}

      isallvalid = DISK_INVALID;
    }

  if (isid.check_not_vacuumed && isid.not_vacuumed_res != DISK_VALID)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_INDEX_FOUND_NOT_VACUUMED, 5,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid);
      isallvalid = isid.not_vacuumed_res;
    }

end:

  if (key == &dbvalue)
    {
      pr_clear_value (key);
    }

  if (isid.oid_list != NULL && isid.oid_list->oidp != NULL)
    {
      shmem_free_and_init (isid.oid_list->oidp);
    }

  /* free index key copy_buf */
  if (isid.copy_buf)
    {
      db_private_free_and_init (thread_p, isid.copy_buf);
    }

  if (is_scancache_started && heap_scancache_end (thread_p, &scan_cache) != NO_ERROR)
    {
      isallvalid = DISK_INVALID;
    }

  if (is_bt_checkscan_started)
    {
      btree_keyoid_checkscan_end (thread_p, &bt_checkscan);
    }

  if (is_attrinfo_started)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }

  return isallvalid;

error:
  isallvalid = DISK_ERROR;
  goto end;
}

/*
 * locator_check_unique_btree_entries () - Check consistency of unique btree entries
 *                                    and heaps
 *
 * return: valid
 *
 *   btid(in): Btree identifier
 *   class_oid(in):
 *   classrec(in):
 *   attr_ids(in): Array of indexed attributes for the btid
 *   repair(in):
 *
 * Note: Check the consistency of the unique btree entries against the
 *              instances stored on heap and vice versa.  Unique btrees are
 *              special because they span hierarchies and can have multiple
 *              heaps associated with them.
 */
static DISK_ISVALID
locator_check_unique_btree_entries (THREAD_ENTRY * thread_p, BTID * btid, OID * cls_oid, RECDES * classrec,
				    ATTR_ID * attr_ids, const char *btname, bool repair)
{
  DISK_ISVALID isvalid = DISK_VALID, isallvalid = DISK_VALID;
  OID inst_oid, *p_inst_oid = &inst_oid;
  RECDES record = RECDES_INITIALIZER, *p_record = &record;
  SCAN_CODE scan;
  HEAP_SCANCACHE *scan_cache = NULL;
  BTREE_CHECKSCAN bt_checkscan;
  BTREE_SCAN bt_scan;
  HEAP_CACHE_ATTRINFO attr_info;
  DB_VALUE *key = NULL;
  DB_VALUE dbvalue;
  int num_btree_oids = 0, num_heap_oids = 0, num_nulls = 0;
  int oid_cnt;
  OID *oid_area = NULL;
  int num_classes, scancache_inited = 0, attrinfo_inited = 0;
  int i, j, index_id;
  HFID *hfids = NULL, *hfid = NULL;
  OID *class_oids = NULL, *class_oid = NULL;
  INDX_SCAN_ID isid;
  BTREE_ISCAN_OID_LIST oid_list;
  char buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_buf;
  char *classname = NULL;
  KEY_VAL_RANGE key_val_range;
  OR_INDEX *index;
  DB_LOGICAL ev_res = V_UNKNOWN;
  int partition_local_index = 0;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;
#if defined(SERVER_MODE)
  int tran_index;
#else
  long long btree_oid_cnt, btree_null_cnt, btree_key_cnt;
#endif /* SERVER_MODE */
  bool bt_checkscan_inited = false;
  bool is_heap_counted = true;	/* Step 1 counted every object of the heaps */
  bool is_btree_counted = true;	/* Step 2 counted every object of the index */

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      return DISK_ERROR;
    }
  db_make_null (&dbvalue);

  aligned_buf = PTR_ALIGN (buf, MAX_ALIGNMENT);

#if defined(SERVER_MODE)
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
#endif /* SERVER_MODE */

  scan_init_index_scan (&isid, NULL, mvcc_snapshot);

  /* get all the heap files associated with this unique btree */
  if (or_get_unique_hierarchy (thread_p, classrec, attr_ids[0], btid, &class_oids, &hfids, &num_classes,
			       &partition_local_index) != NO_ERROR
      || class_oids == NULL || hfids == NULL || num_classes < 1)
    {
      if (class_oids != NULL)
	{
	  shmem_free_and_init (class_oids);
	}

      if (hfids != NULL)
	{
	  shmem_free_and_init (hfids);
	}

      goto error;
    }

  /*
   * Step 1) Check if all instances of all the heaps are in the unique btree.
   */

  scan_cache = (HEAP_SCANCACHE *) shmem_alloc_unlimited (SHMEM_ID_SCAN_OID_POOL, num_classes * sizeof (HEAP_SCANCACHE));
  if (scan_cache == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, num_classes * sizeof (HEAP_SCANCACHE));
      goto error;
    }

  if (partition_local_index == 1)
    {
      if (num_classes == 1)
	{
	  /* partition class with local index */
	  COPY_OID (&class_oids[0], cls_oid);
	  or_class_hfid (classrec, &hfids[0]);
	}
      else
	{
	  /* a partitioned class and a local index */
	  goto end;
	}
    }

  for (j = 0; j < num_classes; j++)
    {
      hfid = &hfids[j];
      class_oid = &class_oids[j];

      /* Start a scan cursor and a class attribute information */
      if (heap_scancache_start (thread_p, &scan_cache[j], hfid, class_oid, true, mvcc_snapshot) != NO_ERROR)
	{
	  goto error;
	}
      scancache_inited++;

      index_id = heap_attrinfo_start_with_btid (thread_p, class_oid, btid, &attr_info);
      if (index_id < 0)
	{
	  goto error;
	}
      index = &(attr_info.last_classrepr->indexes[index_id]);
      assert (index != NULL);

      attrinfo_inited = 1;

      /* start a check-scan on index */
      if (btree_keyoid_checkscan_start (thread_p, btid, &bt_checkscan) != NO_ERROR)
	{
	  goto error;
	}
      bt_checkscan_inited = true;

      inst_oid.volid = hfid->vfid.volid;
      inst_oid.pageid = NULL_PAGEID;
      inst_oid.slotid = NULL_SLOTID;

      /* the filter, the values and the key read the record in turn, and fetching an old representation for one may
       * let the page go (CBRD-29127): a copy */
      while ((scan = heap_next (thread_p, hfid, class_oid, &inst_oid, &record, &scan_cache[j], COPY,
				HEAP_RECDES_DONT_CONSUME_RAW_BYTES)) == S_SUCCESS)
	{
	  num_heap_oids++;

	  if (index->filter_predicate)
	    {
	      if (locator_eval_filter_predicate
		  (thread_p, btid, index->filter_predicate, class_oid, &p_inst_oid, 1, &p_record, &ev_res) != NO_ERROR)
		{
		  goto error;
		}
	      else if (ev_res != V_TRUE)
		{
		  continue;
		}
	    }

	  /* Make sure that the index entry exists */
	  if ((heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &record, &attr_info) != NO_ERROR)
	      ||
	      ((key =
		heap_attrvalue_get_key (thread_p, index_id, &attr_info, &record, btid, &dbvalue, aligned_buf, NULL,
					NULL)) == NULL))
	    {
	      if (isallvalid != DISK_INVALID)
		{
		  isallvalid = DISK_ERROR;
		}
	    }
	  else
	    {
	      assert (key != NULL);

	      if (db_value_is_null (key) || btree_multicol_key_is_null (key))
		{
		  num_nulls++;
		}
	      else
		{
		  isvalid = btree_keyoid_checkscan_check (thread_p, &bt_checkscan, class_oid, key, &inst_oid);

		  if (er_errid () == ER_INTERRUPTED)
		    {
		      /* in case of user interrupt */
		      goto error;
		    }

		  if (isvalid == DISK_ERROR)
		    {
		      /* The pair could not be checked. Go on with the other objects, but do not report the index
		       * consistent. */
		      if (isallvalid != DISK_INVALID)
			{
			  isallvalid = DISK_ERROR;
			}
		    }
		  else if (isvalid == DISK_INVALID)
		    {
		      if (repair)
			{
			  isvalid = locator_repair_btree_by_insert (thread_p, class_oid, btid, key, &inst_oid);
			}

		      if (isvalid == DISK_INVALID)
			{
			  char *key_dmp;

			  key_dmp = pr_valstring (key);
			  if (!OID_ISNULL (class_oid))
			    {
			      if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
				{
				  /* ignore */
				  er_clear ();
				}
			    }

			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE1, 12,
				  (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*",
				  class_oid->volid, class_oid->pageid, class_oid->slotid,
				  (key_dmp) ? key_dmp : "_NULL_KEY", inst_oid.volid, inst_oid.pageid, inst_oid.slotid,
				  btid->vfid.volid, btid->vfid.fileid, btid->root_pageid);

			  if (key_dmp)
			    {
			      db_private_free (thread_p, key_dmp);
			    }

			  if (classname)
			    {
			      shmem_free_and_init (classname);
			    }

			  if (isallvalid != DISK_INVALID)
			    {
			      isallvalid = isvalid;
			    }
			}
		    }
		}
	    }

	  if (key == &dbvalue)
	    {
	      pr_clear_value (key);
	    }
	}

      if (scan != S_END)
	{
	  if (er_errid () == ER_INTERRUPTED)
	    {
	      /* in case of user interrupt */
	      goto error;
	    }

	  /* The heap scan stopped early, so num_heap_oids is not the number of objects of the heaps. */
	  is_heap_counted = false;
	  if (isallvalid != DISK_INVALID)
	    {
	      isallvalid = DISK_ERROR;
	    }
	}

      /* close the index check-scan */
      btree_keyoid_checkscan_end (thread_p, &bt_checkscan);
      bt_checkscan_inited = false;

      /* Finish scan cursor and class attribute cache information */
      heap_attrinfo_end (thread_p, &attr_info);
      attrinfo_inited = 0;
    }

  /*
   * Step 2) Check that all the btree entries are members of one of the heaps.
   */

  BTREE_INIT_SCAN (&bt_scan);

  isid.oid_list = &oid_list;
  isid.oid_list->oid_cnt = 0;
  isid.oid_list->oidp = (OID *) shmem_alloc_unlimited (SHMEM_ID_SCAN_OID_POOL, ISCAN_OID_BUFFER_CAPACITY);
  if (isid.oid_list->oidp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) ISCAN_OID_BUFFER_SIZE);
      goto error;
    }
  isid.oid_list->capacity = ISCAN_OID_BUFFER_CAPACITY / OR_OID_SIZE;
  isid.oid_list->max_oid_cnt = isid.oid_list->capacity;
  isid.oid_list->next_list = NULL;
  /* alloc index key copy_buf */
  isid.copy_buf = (char *) db_private_alloc (thread_p, DBVAL_BUFSIZE);
  if (isid.copy_buf == NULL)
    {
      goto error;
    }
  isid.copy_buf_len = DBVAL_BUFSIZE;

  if (heap_scancache_start (thread_p, &isid.scan_cache, hfid, class_oid, true, mvcc_snapshot) != NO_ERROR)
    {
      goto error;
    }

  isid.check_not_vacuumed = true;
  db_make_null (&key_val_range.key1);
  db_make_null (&key_val_range.key2);
  key_val_range.range = INF_INF;
  key_val_range.num_index_term = 0;

  do
    {
      /* search index */
      if (btree_prepare_bts (thread_p, &bt_scan, btid, &isid, &key_val_range, NULL, NULL, NULL, NULL, false, NULL) !=
	  NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  is_btree_counted = false;
	  break;
	}
      if (btree_range_scan (thread_p, &bt_scan, btree_range_scan_select_visible_oids) != NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  is_btree_counted = false;
	  break;
	}
      oid_cnt = bt_scan.n_oids_read_last_iteration;

      /* TODO: unique with prefix length */
      /* ^ What is this TODO? ^ */

      if (oid_cnt == -1)
	{
	  assert (false);
	  is_btree_counted = false;
	  break;
	}

      oid_area = isid.oid_list->oidp;

      num_btree_oids += oid_cnt;
      for (i = 0; i < oid_cnt; i++)
	{
	  if (!heap_does_exist (thread_p, NULL, &oid_area[i]))
	    {
	      isvalid = DISK_INVALID;
	      if (repair)
		{
		  /* don't care about filter predicate here since we are sure that oid_area[i] is contained in tree the
		   * keys has been already S_LOCK-ed. */
		  isvalid = locator_repair_btree_by_delete (thread_p, class_oid, btid, &oid_area[i]);
		}

	      if (isvalid == DISK_VALID)
		{
		  num_btree_oids--;
		}
	      else
		{
		  if (!OID_ISNULL (class_oid))
		    {
		      if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
			{
			  /* ignore */
			  er_clear ();
			}
		    }

		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE2, 11,
			  (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*",
			  class_oid->volid, class_oid->pageid, class_oid->slotid, oid_area[i].volid, oid_area[i].pageid,
			  oid_area[i].slotid, btid->vfid.volid, btid->vfid.fileid, btid->root_pageid);

		  if (classname)
		    {
		      shmem_free_and_init (classname);
		    }

		  isallvalid = DISK_INVALID;
		}
	    }
	  else
	    {
	      OID cl_oid;
	      int found = 0;

	      /*
	       * check to make sure that the OID is one of the OIDs from our
	       * list of classes.
	       */
	      if (heap_get_class_oid (thread_p, &oid_area[i], &cl_oid) != S_SUCCESS)
		{
		  (void) heap_scancache_end (thread_p, &isid.scan_cache);
		  goto error;
		}

	      for (j = 0, found = 0; found == 0 && class_oids != NULL && j < num_classes; j++)
		{
		  if (OID_EQ (&cl_oid, &(class_oids[j])))
		    {
		      found = 1;
		    }
		}

	      if (!found)
		{
		  if (!OID_ISNULL (class_oid))
		    {
		      if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
			{
			  /* ignore */
			  er_clear ();
			}
		    }

		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE8, 11,
			  (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*",
			  class_oid->volid, class_oid->pageid, class_oid->slotid, oid_area[i].volid, oid_area[i].pageid,
			  oid_area[i].slotid, btid->vfid.volid, btid->vfid.fileid, btid->root_pageid);

		  if (classname)
		    {
		      shmem_free_and_init (classname);
		    }
		  isallvalid = DISK_INVALID;
		}
	    }
	}
    }
  while (!BTREE_END_OF_SCAN (&bt_scan));

  shmem_free_and_init (isid.oid_list->oidp);
  /* free index key copy_buf */
  if (isid.copy_buf)
    {
      db_private_free_and_init (thread_p, isid.copy_buf);
    }

  if (heap_scancache_end (thread_p, &isid.scan_cache) != NO_ERROR)
    {
      goto error;
    }

  /* check to see that the btree root statistics are correct. */
#if defined(SA_MODE)
  if (logtb_get_global_unique_stats (thread_p, btid, &btree_oid_cnt, &btree_null_cnt, &btree_key_cnt) != NO_ERROR)
    {
      goto error;
    }
#endif

  /* Do the numbers add up? A scan that stopped early (an interrupt or an error) has no number to compare, and the
   * index is not reported consistent then. */
  if (!is_heap_counted || !is_btree_counted)
    {
      if (isallvalid != DISK_INVALID)
	{
	  isallvalid = DISK_ERROR;
	}
    }
  else if (num_heap_oids != num_btree_oids + num_nulls)
    {
      if (!OID_ISNULL (class_oid))
	{
	  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE4, 11,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid, num_heap_oids, num_btree_oids, num_nulls, btid->vfid.volid,
	      btid->vfid.fileid, btid->root_pageid);

      if (classname)
	{
	  shmem_free_and_init (classname);
	}

      isallvalid = DISK_INVALID;
    }

#if defined(SA_MODE)
  if (is_heap_counted && num_heap_oids != btree_oid_cnt)
    {
      if (!OID_ISNULL (class_oid))
	{
	  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE5, 10,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid, num_heap_oids, btree_oid_cnt, btid->vfid.volid, btid->vfid.fileid,
	      btid->root_pageid);

      if (classname)
	{
	  shmem_free_and_init (classname);
	}

      isallvalid = DISK_INVALID;
    }

  if (is_heap_counted && num_nulls != btree_null_cnt)
    {
      if (!OID_ISNULL (class_oid))
	{
	  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE7, 10,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid, num_nulls, btree_null_cnt, btid->vfid.volid, btid->vfid.fileid,
	      btid->root_pageid);

      if (classname)
	{
	  shmem_free_and_init (classname);
	}
      isallvalid = DISK_INVALID;
    }

  /* finally check if the btree thinks that it is unique */
  if (btree_oid_cnt != btree_null_cnt + btree_key_cnt)
    {
      if (!OID_ISNULL (class_oid))
	{
	  if (heap_get_class_name (thread_p, class_oid, &classname) != NO_ERROR)
	    {
	      /* ignore */
	      er_clear ();
	    }
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE6, 11,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid, btree_oid_cnt, btree_null_cnt, btree_key_cnt, btid->vfid.volid,
	      btid->vfid.fileid, btid->root_pageid);

      if (classname)
	{
	  shmem_free_and_init (classname);
	}

      isallvalid = DISK_INVALID;
    }
#endif

  if (isid.check_not_vacuumed && isid.not_vacuumed_res != DISK_VALID)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_INDEX_FOUND_NOT_VACUUMED, 5,
	      (btname) ? btname : "*UNKNOWN-INDEX*", (classname) ? classname : "*UNKNOWN-CLASS*", class_oid->volid,
	      class_oid->pageid, class_oid->slotid);
      isallvalid = isid.not_vacuumed_res;
    }

end:

  for (j = 0; j < scancache_inited; j++)
    {
      if (heap_scancache_end (thread_p, &scan_cache[j]) != NO_ERROR)
	{
	  goto error;
	}
    }

  if (scan_cache)
    {
      shmem_free_and_init (scan_cache);
    }

  shmem_free_and_init (class_oids);
  shmem_free_and_init (hfids);

  return isallvalid;

error:

  if (isid.oid_list != NULL && isid.oid_list->oidp != NULL)
    {
      shmem_free_and_init (isid.oid_list->oidp);
    }

  /* free index key copy_buf */
  if (isid.copy_buf)
    {
      db_private_free_and_init (thread_p, isid.copy_buf);
    }

  if (class_oids)
    {
      shmem_free_and_init (class_oids);
    }

  if (hfids)
    {
      shmem_free_and_init (hfids);
    }

  if (attrinfo_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }

  for (j = 0; j < scancache_inited; j++)
    {
      (void) heap_scancache_end (thread_p, &scan_cache[j]);
    }

  if (scan_cache)
    {
      shmem_free_and_init (scan_cache);
    }

  if (bt_checkscan_inited)
    {
      btree_keyoid_checkscan_end (thread_p, &bt_checkscan);
    }

  return DISK_ERROR;
}

/*
 * locator_check_class () - Check consistency of a class
 *
 * return: valid
 *
 *   repair(in):
 */
DISK_ISVALID
locator_check_class (THREAD_ENTRY * thread_p, OID * class_oid, RECDES * peek, HFID * class_hfid, BTID * index_btid,
		     bool repair)
{
  DISK_ISVALID isvalid = DISK_VALID, rv = DISK_VALID;
  HEAP_CACHE_ATTRINFO attr_info;
  int i;
  HEAP_IDX_ELEMENTS_INFO idx_info;
  BTID *btid;
  ATTR_ID *attrids = NULL;
  int n_attrs;
  char *btname = NULL;
  int *attrs_prefix_length = NULL;

  if (heap_attrinfo_start_with_index (thread_p, class_oid, peek, &attr_info, &idx_info) < 0)
    {
      return DISK_ERROR;
    }

  if (idx_info.num_btids <= 0)
    {
      heap_attrinfo_end (thread_p, &attr_info);
      return DISK_VALID;
    }

  for (i = 0; i < idx_info.num_btids && rv != DISK_ERROR; i++)
    {
      btid = heap_indexinfo_get_btid (i, &attr_info);
      if (btid == NULL)
	{
	  isvalid = DISK_ERROR;
	  break;
	}

      if (index_btid != NULL && !BTID_IS_EQUAL (btid, index_btid))
	{
	  continue;
	}

      n_attrs = heap_indexinfo_get_num_attrs (i, &attr_info);
      if (n_attrs <= 0)
	{
	  isvalid = DISK_ERROR;
	  break;
	}

      attrids = (ATTR_ID *) shmem_alloc_unlimited (SHMEM_ID_SCAN_OID_POOL, n_attrs * sizeof (ATTR_ID));
      if (attrids == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, n_attrs * sizeof (ATTR_ID));
	  isvalid = DISK_ERROR;
	  break;
	}

      if (heap_indexinfo_get_attrids (i, &attr_info, attrids) != NO_ERROR)
	{
	  shmem_free_and_init (attrids);
	  isvalid = DISK_ERROR;
	  break;
	}

      attrs_prefix_length = (int *) shmem_alloc_unlimited (SHMEM_ID_SCAN_OID_POOL, n_attrs * sizeof (int));
      if (attrs_prefix_length == NULL)
	{
	  shmem_free_and_init (attrids);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, n_attrs * sizeof (int));
	  isvalid = DISK_ERROR;
	  break;
	}

      if (heap_indexinfo_get_attrs_prefix_length (i, &attr_info, attrs_prefix_length, n_attrs) != NO_ERROR)
	{
	  shmem_free_and_init (attrids);
	  shmem_free_and_init (attrs_prefix_length);
	  isvalid = DISK_ERROR;
	  break;
	}

      if (heap_get_indexinfo_of_btid (thread_p, class_oid, btid, NULL, NULL, NULL, NULL, &btname, NULL) != NO_ERROR)
	{
	  shmem_free_and_init (attrids);
	  shmem_free_and_init (attrs_prefix_length);
	  isvalid = DISK_ERROR;
	  break;
	}

      if (xbtree_get_unique_pk (thread_p, btid))
	{
	  rv = locator_check_unique_btree_entries (thread_p, btid, class_oid, peek, attrids, btname, repair);
	}
      else
	{
	  rv =
	    locator_check_btree_entries (thread_p, btid, class_hfid, class_oid, n_attrs, attrids, attrs_prefix_length,
					 btname, repair);
	}
      if (rv != DISK_VALID)
	{
	  isvalid = DISK_ERROR;
	}

      shmem_free_and_init (attrids);
      if (attrs_prefix_length)
	{
	  shmem_free_and_init (attrs_prefix_length);
	}
      if (btname)
	{
	  shmem_free_and_init (btname);
	}
    }

  heap_attrinfo_end (thread_p, &attr_info);
  return isvalid;
}

/*
 * locator_check_by_class_oid () - Check consistency of a class
 *
 * return: valid
 *
 *   repair(in):
 *
 */
DISK_ISVALID
locator_check_by_class_oid (THREAD_ENTRY * thread_p, OID * cls_oid, HFID * hfid, BTID * index_btid, bool repair)
{
  RECDES copy_rec = RECDES_INITIALIZER;
  HEAP_SCANCACHE scan;
  HFID root_hfid;
  DISK_ISVALID rv = DISK_ERROR;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      return DISK_ERROR;
    }

  if (boot_find_root_heap (&root_hfid) != NO_ERROR || HFID_IS_NULL (&root_hfid))
    {
      return DISK_ERROR;
    }

  if (heap_scancache_start (thread_p, &scan, &root_hfid, oid_Root_class_oid, true, mvcc_snapshot) != NO_ERROR)
    {
      return DISK_ERROR;
    }

  if (heap_get_class_record (thread_p, cls_oid, &copy_rec, &scan, COPY) != S_SUCCESS)
    {
      heap_scancache_end (thread_p, &scan);
      return DISK_ERROR;
    }

  /* lock class and unlatch page */
  if (lock_object (thread_p, cls_oid, oid_Root_class_oid, IS_LOCK, LK_COND_LOCK) != LK_GRANTED)
    {
      if (scan.page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &scan.page_watcher);
	}

      if (lock_object (thread_p, cls_oid, oid_Root_class_oid, IS_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  heap_scancache_end (thread_p, &scan);
	  return DISK_ERROR;
	}

      copy_rec.data = NULL;
      if (heap_get_class_record (thread_p, cls_oid, &copy_rec, &scan, COPY) != S_SUCCESS)
	{
	  lock_unlock_object (thread_p, cls_oid, oid_Root_class_oid, IS_LOCK, true);
	  heap_scancache_end (thread_p, &scan);
	  return DISK_ERROR;
	}
    }

  /* we have lock on class_oid, record COPYed, while page is latched */
  if (scan.page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &scan.page_watcher);
    }

  rv = locator_check_class (thread_p, cls_oid, &copy_rec, hfid, index_btid, repair);

  lock_unlock_object (thread_p, cls_oid, oid_Root_class_oid, IS_LOCK, true);

  heap_scancache_end (thread_p, &scan);

  return rv;
}

/*
 * locator_check_all_entries_of_all_btrees () - Check consistency of all
 *						entries of all btrees
 *
 * return: valid
 *
 *   repair(in):
 *
 * Note: Check the consistency of all entries of all btrees against the
 *              the corresponding heaps.
 */
DISK_ISVALID
locator_check_all_entries_of_all_btrees (THREAD_ENTRY * thread_p, bool repair)
{
  RECDES copy_rec = RECDES_INITIALIZER;	/* Record descriptor for copy object */
  HFID root_hfid;
  HFID hfid;
  OID oid;
  HEAP_SCANCACHE scan;
  SCAN_CODE code = S_SUCCESS;
  DISK_ISVALID isallvalid = DISK_VALID;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      return DISK_ERROR;
    }

  /*
   * Find all the classes.
   * If the class has an index, check the logical consistency of the index
   */

  /* Find the heap for the root classes */

  if (boot_find_root_heap (&root_hfid) != NO_ERROR || HFID_IS_NULL (&root_hfid))
    {
      return DISK_ERROR;
    }

  if (heap_scancache_start (thread_p, &scan, &root_hfid, oid_Root_class_oid, true, mvcc_snapshot) != NO_ERROR)
    {
      return DISK_ERROR;
    }

  oid.volid = root_hfid.vfid.volid;
  oid.pageid = NULL_PAGEID;
  oid.slotid = NULL_SLOTID;

  while (isallvalid != DISK_ERROR)
    {
      copy_rec.data = NULL;
      code = heap_next (thread_p, &root_hfid, oid_Root_class_oid, &oid, &copy_rec, &scan, COPY,
			HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
      if (code != S_SUCCESS)
	{
	  break;
	}

      or_class_hfid (&copy_rec, &hfid);
      if (HFID_IS_NULL (&hfid))
	{
	  continue;
	}

      /* lock class and unlatch page */
      if (lock_object (thread_p, &oid, oid_Root_class_oid, IS_LOCK, LK_COND_LOCK) != LK_GRANTED)
	{
	  if (scan.page_watcher.pgptr != NULL)
	    {
	      pgbuf_ordered_unfix (thread_p, &scan.page_watcher);
	    }

	  if (lock_object (thread_p, &oid, oid_Root_class_oid, IS_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
	    {
	      break;
	    }

	  copy_rec.data = NULL;
	  code = heap_get_class_record (thread_p, &oid, &copy_rec, &scan, COPY);
	  if (code != S_SUCCESS)
	    {
	      break;
	    }
	}

      /* we have lock on class_oid, record COPYed, while page is latched */
      if (scan.page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &scan.page_watcher);
	}

      if (locator_check_class (thread_p, &oid, &copy_rec, &hfid, NULL, repair) != DISK_VALID)
	{
	  isallvalid = DISK_ERROR;
	}

      lock_unlock_object (thread_p, &oid, oid_Root_class_oid, IS_LOCK, true);
    }

  if (code != S_END)
    {
      isallvalid = DISK_ERROR;
    }

  /* End the scan cursor */
  if (heap_scancache_end (thread_p, &scan) != NO_ERROR)
    {
      isallvalid = DISK_ERROR;
    }

  return isallvalid;
}

/*
 * locator_guess_sub_classes () - Guess the subclasses of the given hinted classes
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   lockhint_subclasses(in): lockhint structure which describes classes
 *             The content is updated and the structure itself may be
 *             reallocated
 *
 * Note:This function guess the subclasses identifiers of requested
 *              subclasses for the classes referenced by the lockhint
 *              structure. The lockhint structure is updated to contain the
 *              needed subclasses.
 *
 *              The subclasses are only guessed for lock hint purposes and
 *              they should not be used for any other purposes (it is OK, to
 *              send the objects to the client). That is, the found subclasses
 *              reflects the classes on the server(database volumes) as they
 *              are when the function is invoked; the function does not wait
 *              even when the classes/subclasses may be in the process of been
 *              updated by any transaction.
 *
 *              In general the function is used to approximately find out all
 *              needed subclasses, so that they can be locked along with a
 *              requested set of classes all at once...and not in pieces since
 *              the later can produce deadlocks.
 */
static int
locator_guess_sub_classes (THREAD_ENTRY * thread_p, LC_LOCKHINT ** lockhint_subclasses)
{
  int ref_num;			/* Max and reference number in request area */
  int max_stack;		/* Total size of stack */
  int stack_actual_size;	/* Actual size of stack */
  int *stack;			/* The stack for the search */
  int max_oid_list;		/* Max number of immediate subclasses */
  OID *oid_list = NULL;		/* List of ref for one object */
  HEAP_SCANCACHE scan_cache;	/* Scan cache used for fetching purposes */
  SCAN_CODE scan;		/* Scan return value for an object */
  void *new_ptr;
  RECDES peek_recdes;
  LC_LOCKHINT *lockhint;
  int num_original_classes;
  LOCK lock;
  int i, j, k;
  int error_code = NO_ERROR;

  /*
   * Start a scan cursor for fetching the desired classes.
   */

  error_code = heap_scancache_start (thread_p, &scan_cache, NULL, NULL, true, NULL);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  lockhint = *lockhint_subclasses;

  /*
   * Let's assume a number of subclasses for allocation purposes of the stack.
   * We will assume at least one subclass per class and a minimum of 10
   * subclasses for all requested classes.
   */

  max_stack = lockhint->max_classes * 2;
  if (max_stack < 10)
    {
      max_stack = 10;
    }
  max_oid_list = max_stack;

  stack = (int *) db_private_alloc (thread_p, sizeof (*stack) * max_stack);
  if (stack == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*stack) * max_stack);
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error;
    }
  oid_list = (OID *) shmem_alloc_unlimited (SHMEM_ID_CATALOG_REPR, sizeof (*oid_list) * max_oid_list);
  if (oid_list == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*oid_list) * max_oid_list);
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error;
    }

  /*
   * Obtain the subclasses requested.
   */

  num_original_classes = lockhint->num_classes;
  for (i = 0; i < num_original_classes; i++)
    {
      if (OID_ISNULL (&lockhint->classes[i].oid) || OID_ISTEMP (&lockhint->classes[i].oid)
	  || lockhint->classes[i].need_subclasses <= 0)
	{
	  /*
	   * It has already been visited or we don't care about its subclasses
	   */
	  continue;
	}

      /*
       * Make sure that this is a valid class
       */

      if (!heap_does_exist (thread_p, NULL, &lockhint->classes[i].oid))
	{
	  if (er_errid () == ER_INTERRUPTED)
	    {
	      error_code = ER_INTERRUPTED;
	      goto error;
	    }

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, lockhint->classes[i].oid.volid,
		  lockhint->classes[i].oid.pageid, lockhint->classes[i].oid.slotid);
	  /*
	   * The class did not exist, continue even in the event of errors.
	   * Eliminate this class from the list of requested classes.
	   */
	  OID_SET_NULL (&lockhint->classes[i].oid);
	  continue;
	}

      /*
       * Add the class to the stack and indicate that it has not been visited.
       */

      /* Initialize the stack and push the element */
      stack_actual_size = 0;
      stack[stack_actual_size++] = i;

      /*
       * Star a kind of depth-first search algorithm to find out subclasses
       */

      while (stack_actual_size > 0)
	{
	  /* Pop */
	  ref_num = stack[--stack_actual_size];

	  /*
	   * Get the class to find out its immediate subclasses
	   */

	  scan = heap_get_class_record (thread_p, &lockhint->classes[ref_num].oid, &peek_recdes, &scan_cache, PEEK);
	  if (scan != S_SUCCESS)
	    {
	      if (scan != S_DOESNT_EXIST && (lockhint->quit_on_errors == (int) true || er_errid () == ER_INTERRUPTED))
		{
		  error_code = ER_FAILED;
		  goto error;
		}

	      /*
	       * Continue after an error. Remove the class from the list of
	       * requested classes
	       */

	      if (ref_num == lockhint->num_classes - 1)
		{
		  /* Last element remove it */
		  lockhint->num_classes--;
		}
	      else
		{
		  /* Marked it as invalid */
		  OID_SET_NULL (&lockhint->classes[ref_num].oid);
		}
	      er_clear ();
	      continue;
	    }

	  /*
	   * has the class been visited ?
	   */

	  if (lockhint->classes[i].need_subclasses <= 0)
	    {
	      /*
	       * This class has already been visited;
	       */
	      continue;
	    }


	  /*
	   * Object has never been visited. First time in the stack.
	   * Mark this class as visited.
	   */

	  lockhint->classes[ref_num].need_subclasses = -lockhint->classes[ref_num].need_subclasses;

	  /*
	   * Find all immediate subclasses for this class
	   */

	  OID_SET_NULL (&oid_list[0]);

	  error_code = orc_subclasses_from_record (&peek_recdes, &max_oid_list, &oid_list);
	  if (error_code != NO_ERROR)
	    {
	      if (lockhint->quit_on_errors == (int) true)
		{
		  goto error;
		}

	      /* Continue even in the case of an error */
	      error_code = NO_ERROR;
	      continue;
	    }

	  /*
	   * Add the above references to the stack if these classes have not
	   * been already been visited or if their current level is smaller
	   * than their visited level
	   */

	  for (k = 0; k < max_oid_list && !OID_ISNULL (&oid_list[k]); k++)
	    {
	      /*
	       * Has this class already been listed ?
	       */
	      for (j = 0; j < lockhint->num_classes; j++)
		{
		  if (OID_EQ (&oid_list[k], &lockhint->classes[j].oid))
		    {
		      break;	/* It is already listed */
		    }
		}

	      if (j == lockhint->num_classes)
		{
		  /*
		   * This is the first time we have seen this class. Push the
		   * class onto the stack.
		   * Make sure that we have area in the stack and the lockhint
		   * area
		   */

		  if (stack_actual_size >= max_stack)
		    {
		      /* Expand the stack by two */
		      max_stack = max_stack * 2;
		      new_ptr = db_private_realloc (thread_p, stack, sizeof (*stack) * max_stack);
		      if (new_ptr == NULL)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
				  sizeof (*stack) * max_stack);
			  if (lockhint->quit_on_errors == false)
			    {
			      /* Finish but without an error */
			      break;
			    }
			  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
			  goto error;
			}
		      stack = (int *) new_ptr;
		    }
		  if (lockhint->num_classes >= lockhint->max_classes)
		    {
		      /* Expand the lockhint area by two */
		      new_ptr = locator_reallocate_lockhint (lockhint, (lockhint->max_classes * 2));
		      if (new_ptr == NULL)
			{
			  if (lockhint->quit_on_errors == false)
			    {
			      /* Finish but without an error */
			      break;
			    }
			  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
			  goto error;
			}
		      lockhint = *lockhint_subclasses = (LC_LOCKHINT *) new_ptr;
		    }

		  /*
		   * Push the class on the stack.
		   */

		  /* Push */
		  stack[stack_actual_size++] = lockhint->num_classes;

		  COPY_OID (&lockhint->classes[lockhint->num_classes].oid, &oid_list[k]);
		  lockhint->classes[lockhint->num_classes].chn = CHN_UNKNOWN_ATCLIENT;
		  lockhint->classes[lockhint->num_classes].lock = lockhint->classes[ref_num].lock;
		  lockhint->classes[lockhint->num_classes].need_subclasses = 1;
		  lockhint->num_classes++;

		}
	      else
		{
		  /*
		   * This is a class that has already been listed and it may
		   * have already been visited.
		   */
		  assert (lockhint->classes[j].lock >= NULL_LOCK && lockhint->classes[ref_num].lock >= NULL_LOCK);

		  if (lockhint->classes[j].need_subclasses >= 0)
		    {
		      /*
		       * The class is only listed at this point. It will be
		       * visited later. The lock may need to be changed, as well
		       * as its subclass flag
		       */

		      /* May be lock change */
		      lockhint->classes[j].lock =
			lock_conv (lockhint->classes[j].lock, lockhint->classes[ref_num].lock);

		      /* Make sure that subclasses are obtained */
		      lockhint->classes[j].need_subclasses = 1;
		    }
		  else
		    {
		      /*
		       * This class has already been visited. We may need to
		       * revisit if a lock conversion is needed as a result of
		       * several super classes
		       */
		      lock = lock_conv (lockhint->classes[j].lock, lockhint->classes[ref_num].lock);

		      if (lockhint->classes[j].lock != lock)
			{
			  /*
			   * Re-visit
			   */
			  lockhint->classes[j].lock = lock;
			  lockhint->classes[j].need_subclasses = 1;
			  /* Push */
			  stack[stack_actual_size++] = j;
			}
		    }
		}
	    }
	}
    }

  db_private_free_and_init (thread_p, stack);
  shmem_free_and_init (oid_list);
  error_code = heap_scancache_end (thread_p, &scan_cache);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /*
   * Scan the lockhint area to make the prune levels positive
   */

  for (i = 0; i < lockhint->num_classes; i++)
    {
      lockhint->classes[i].need_subclasses = -lockhint->classes[i].need_subclasses;
    }

  return error_code;

error:

  if (stack)
    {
      db_private_free_and_init (thread_p, stack);
    }
  if (oid_list)
    {
      shmem_free_and_init (oid_list);
    }
  (void) heap_scancache_end (thread_p, &scan_cache);

  return error_code;
}

/*
 * xlocator_find_lockhint_class_oids () - Find the oids associated with the given
 *                                  classes
 *
 * return: LC_FIND_CLASSNAME
 *                        (either of LC_CLASSNAME_EXIST,
 *                                   LC_CLASSNAME_DELETED,
 *                                   LC_CLASSNAME_ERROR)
 *
 *   num_classes(in): Number of needed classes
 *   many_classnames(in): Name of the classes
 *   many_locks(in): The desired lock for each class
 *   many_need_subclasses(in): Wheater or not the subclasses are needed.
 *   many_flags(in): flags associated with class names
 *   guessed_class_oids(in):
 *   guessed_class_chns(in):
 *   quit_on_errors(in): Wheater to continue finding the classes in case of
 *                          an error, such as a class does not exist or a lock
 *                          one a may not be granted.
 *   hlock(in): hlock structure which is set to describe the
 *                          classes
 *   fetch_area(in):
 *
 * Note: This function find the class identifiers of the given class
 *              names and requested subclasses of the above classes, and lock
 *              the classes with given locks. The function does not quit when
 *              an error is found and the value of quit_on_errors is false.
 *              In this case the class (an may be its subclasses) with the
 *              error is not locked/fetched.
 *              The function tries to lock all the classes at once, however if
 *              this fails and the function is allowed to continue when errors
 *              are detected, the classes are locked individually.
 *
 *              The subclasses are only guessed for locking purposed and they
 *              should not be used for any other purposes. For example, the
 *              subclasses should not given to the upper levels of the system.
 *
 *              In general the function is used to find out all needed classes
 *              and lock them togheter.
 */
LC_FIND_CLASSNAME
xlocator_find_lockhint_class_oids (THREAD_ENTRY * thread_p, int num_classes, const char **many_classnames,
				   LOCK * many_locks, int *many_need_subclasses, LC_PREFETCH_FLAGS * many_flags,
				   OID * guessed_class_oids, int *guessed_class_chns, bool quit_on_errors,
				   LC_LOCKHINT ** hlock, LC_COPYAREA ** fetch_area)
{
  int tran_index;
  LOCATOR_CLASSNAME_ENTRY *entry;
  const char *classname;
  LOCK tmp_lock;
  LC_FIND_CLASSNAME find = LC_CLASSNAME_EXIST;
  LC_FIND_CLASSNAME allfind = LC_CLASSNAME_EXIST;
  bool allneed_subclasses = false;
  int retry;
  int i, j;
  int n;
#if !defined(NDEBUG)
  int check_own;
#endif

  *fetch_area = NULL;

  /*
   * Let's assume the number of classes that are going to be described in the
   * lockhint area.
   */

  *hlock = locator_allocate_lockhint (num_classes, quit_on_errors);
  if (*hlock == NULL)
    {
      return LC_CLASSNAME_ERROR;
    }

  /*
   * Find the class oids of the given classnames.
   */

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  for (i = 0; i < num_classes && (allfind == LC_CLASSNAME_EXIST || quit_on_errors == false); i++)
    {
      classname = many_classnames[i];
      if (classname == NULL || !(many_flags[i] & LC_PREF_FLAG_LOCK))
	{
	  continue;
	}

      if (many_need_subclasses[i])
	{
	  allneed_subclasses = true;
	}

      n = (*hlock)->num_classes;
      find = LC_CLASSNAME_EXIST;
      retry = 1;

      while (retry)
	{
	  retry = 0;

	  /*
	   * Describe the hinted class
	   */

	  (*hlock)->classes[n].chn = CHN_UNKNOWN_ATCLIENT;
	  (*hlock)->classes[n].lock = many_locks[i];
	  (*hlock)->classes[n].need_subclasses = many_need_subclasses[i];

	  if (csect_enter_as_reader (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE, INF_WAIT) != NO_ERROR)
	    {
	      assert (false);
	      return LC_CLASSNAME_ERROR;
	    }

	  entry = ((LOCATOR_CLASSNAME_ENTRY *) mht_get (locator_Mht_classnames, classname));

	  if (entry != NULL)
	    {
	      COPY_OID (&(*hlock)->classes[n].oid, &entry->e_current.oid);
	      assert (find == LC_CLASSNAME_EXIST);

	      if (locator_is_exist_class_name_entry (thread_p, entry))
		{
		  assert (find == LC_CLASSNAME_EXIST);	/* OK, go ahead */
		}
	      else
		{
		  assert (entry->e_current.action != LC_CLASSNAME_EXIST);

		  /*
		   * We can only proceed if the entry belongs to the current
		   * transaction, otherwise, we must lock the class associated
		   * with the classname and retry the operation once the lock
		   * is granted.
		   */
		  assert (find == LC_CLASSNAME_EXIST);

		  if (entry->e_tran_index == tran_index)
		    {
		      if (entry->e_current.action == LC_CLASSNAME_DELETED
			  || entry->e_current.action == LC_CLASSNAME_DELETED_RENAME)
			{
			  find = LC_CLASSNAME_DELETED;
			}
		      else
			{
			  assert (find == LC_CLASSNAME_EXIST);	/* OK, go ahead */
			}
		    }
		  else
		    {
		      csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

		      /*
		       * Do not know the fate of this entry until the transaction is
		       * committed or aborted. Get the lock and retry later on.
		       */
		      if ((*hlock)->classes[n].lock != NULL_LOCK)
			{
			  tmp_lock = (*hlock)->classes[n].lock;
			}
		      else
			{
			  tmp_lock = IS_LOCK;
			}

		      if (lock_object (thread_p, &(*hlock)->classes[n].oid, oid_Root_class_oid, tmp_lock,
				       LK_UNCOND_LOCK) != LK_GRANTED)
			{
			  /*
			   * Unable to acquired the lock; exit retry-loop
			   */
			  allfind = find = LC_CLASSNAME_ERROR;
			  assert (allfind == LC_CLASSNAME_ERROR);
			}
		      else
			{
			  /*
			   * Try again
			   * Remove the lock.. since the above was a dirty read
			   */
			  lock_unlock_object (thread_p, &(*hlock)->classes[n].oid, oid_Root_class_oid, tmp_lock, true);
			  retry = 1;
			}

		      /* already exit cset */
		      continue;
		    }
		}
	    }
	  else
	    {
	      assert (entry == NULL);

	      find = LC_CLASSNAME_DELETED;
	    }

#if !defined(NDEBUG)
	  check_own = csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
	  assert (check_own >= 1);
#endif

	  csect_exit (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);

	}			/* while (retry) */

      if (find == LC_CLASSNAME_EXIST)
	{
	  /*
	   * If the client has guessed the right class_oid, use the cache
	   * coherency number on the client to avoid sending the class object
	   */
	  if (guessed_class_oids != NULL && OID_EQ (&(*hlock)->classes[n].oid, &guessed_class_oids[i]))
	    {
	      (*hlock)->classes[n].chn = guessed_class_chns[i];
	    }

	  n++;
	  (*hlock)->num_classes = n;
	}
      else
	{
	  if (allfind != LC_CLASSNAME_ERROR)
	    {
	      allfind = find;
	    }
	  if (find == LC_CLASSNAME_DELETED)
	    {
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LC_UNKNOWN_CLASSNAME, 1, classname);
	    }
	}
    }				/* for (i = 0; ... ) */

  /*
   * Eliminate any duplicates. Note that we did not want to do above since
   * we did not want to modify the original arrays.
   */

  for (i = 0; i < (*hlock)->num_classes; i++)
    {
      if (OID_ISNULL (&(*hlock)->classes[i].oid))
	{
	  continue;
	}
      /*
       * Is this duplicated ?
       */
      for (j = i + 1; j < (*hlock)->num_classes; j++)
	{
	  if (OID_EQ (&(*hlock)->classes[i].oid, &(*hlock)->classes[j].oid))
	    {
	      /* Duplicate class, merge the lock and the subclass entry */
	      assert ((*hlock)->classes[i].lock >= NULL_LOCK && (*hlock)->classes[j].lock >= NULL_LOCK);
	      (*hlock)->classes[i].lock = lock_conv ((*hlock)->classes[i].lock, (*hlock)->classes[j].lock);

	      if ((*hlock)->classes[i].need_subclasses == 0)
		{
		  (*hlock)->classes[i].need_subclasses = (*hlock)->classes[j].need_subclasses;
		}

	      /* Now eliminate the entry */
	      OID_SET_NULL (&(*hlock)->classes[j].oid);
	    }
	}
    }

  /*
   * Do we need to get subclasses ?
   */

  if (allneed_subclasses == true && (allfind == LC_CLASSNAME_EXIST || quit_on_errors == false))
    {
      if (locator_guess_sub_classes (thread_p, &(*hlock)) != NO_ERROR)
	{
	  allfind = LC_CLASSNAME_ERROR;
	}
    }

  if (allfind == LC_CLASSNAME_EXIST || quit_on_errors == false)
    {
      if (xlocator_fetch_lockhint_classes (thread_p, (*hlock), fetch_area) != NO_ERROR)
	{
	  allfind = LC_CLASSNAME_ERROR;
	  if (quit_on_errors == true)
	    {
	      locator_free_lockhint ((*hlock));
	      *hlock = NULL;
	    }
	}
    }
  else
    {
      locator_free_lockhint ((*hlock));
      *hlock = NULL;
    }

  if (logtb_tran_prepare_count_optim_classes (thread_p, many_classnames, many_flags, num_classes) != NO_ERROR)
    {
      allfind = LC_CLASSNAME_ERROR;
    }

  return allfind;
}

/*
 * xlocator_fetch_lockhint_classes () - Lock and fetch a set of classes
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   lockhint(in): Description of hinted classses
 *   fetch_area(in/out): Pointer to area where the objects are placed
 *
 */
int
xlocator_fetch_lockhint_classes (THREAD_ENTRY * thread_p, LC_LOCKHINT * lockhint, LC_COPYAREA ** fetch_area)
{
  LOCATOR_RETURN_NXOBJ nxobj;	/* Description to return next object */
  LC_COPYAREA_DESC prefetch_des;	/* Descriptor for decache of objects related to transaction isolation level */
  SCAN_CODE scan = S_SUCCESS;
  int copyarea_length;
  int i;
  int error_code = NO_ERROR;

  *fetch_area = NULL;

  if (lockhint->num_classes <= 0)
    {
      lockhint->num_classes_processed = lockhint->num_classes;
      return NO_ERROR;
    }

  if (lockhint->num_classes_processed == -1)
    {
      /*
       * FIRST CALL.
       * Initialize num of object processed.
       */
      lockhint->num_classes_processed = 0;

      /* Obtain the locks */
      if (lock_classes_lock_hint (thread_p, lockhint) != LK_GRANTED)
	{
	  if (lockhint->quit_on_errors != false)
	    {
	      return ER_FAILED;
	    }
	  else
	    {
	      error_code = ER_FAILED;
	      /* Lock individual classes */
	      for (i = 0; i < lockhint->num_classes; i++)
		{
		  if (OID_ISNULL (&lockhint->classes[i].oid))
		    {
		      continue;
		    }
		  if (lock_object (thread_p, &lockhint->classes[i].oid, oid_Root_class_oid, lockhint->classes[i].lock,
				   LK_UNCOND_LOCK) != LK_GRANTED)
		    {
		      OID_SET_NULL (&lockhint->classes[i].oid);
		    }
		  else
		    {
		      /* We are unable to continue since we lock at least one */
		      error_code = NO_ERROR;
		    }
		}
	      if (error_code != NO_ERROR)
		{
		  return error_code;
		}
	    }
	}
    }

  /*
   * Start a scan cursor for getting the classes
   */

  error_code = heap_scancache_start (thread_p, &nxobj.area_scancache, NULL, NULL, true, NULL);
  if (error_code != NO_ERROR)
    {
      lock_unlock_classes_lock_hint (thread_p, lockhint);
      return error_code;
    }

  nxobj.ptr_scancache = &nxobj.area_scancache;

  /*
   * Assume that there are not any classes larger than one page. If there are
   * the number of pages is fixed later.
   */

  /* Assume that the needed object can fit in one page */
  copyarea_length = DB_PAGESIZE;

  nxobj.mobjs = NULL;
  nxobj.comm_area = NULL;

  while (scan == S_SUCCESS && (lockhint->num_classes_processed < lockhint->num_classes))
    {
      nxobj.comm_area = locator_allocate_copy_area_by_length (copyarea_length);
      if (nxobj.comm_area == NULL)
	{
	  (void) heap_scancache_end (thread_p, &nxobj.area_scancache);
	  lock_unlock_classes_lock_hint (thread_p, lockhint);
	  return ER_FAILED;
	}

      nxobj.mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (nxobj.comm_area);
      nxobj.obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (nxobj.mobjs);
      LC_RECDES_IN_COPYAREA (nxobj.comm_area, &nxobj.recdes);
      nxobj.area_offset = 0;
      nxobj.mobjs->num_objs = 0;

      /*
       * Place the classes on the communication area, don't place those classes
       * with correct chns.
       */

      for (i = lockhint->num_classes_processed; scan == S_SUCCESS && i < lockhint->num_classes; i++)
	{
	  if (OID_ISNULL (&lockhint->classes[i].oid) || OID_ISTEMP (&lockhint->classes[i].oid))
	    {
	      lockhint->num_classes_processed += 1;
	      continue;
	    }

	  /* Now return the object */
	  /* Since classes are already locked, call locator_lock_and_return_object with NULL_LOCK as lock_mode argument
	   * to skip locking. */
	  scan =
	    locator_lock_and_return_object (thread_p, &nxobj, oid_Root_class_oid, &lockhint->classes[i].oid,
					    lockhint->classes[i].chn, NULL_LOCK, S_SELECT);
	  if (scan == S_SUCCESS)
	    {
	      lockhint->num_classes_processed += 1;
	    }
	  else if (scan == S_DOESNT_FIT && nxobj.mobjs->num_objs == 0)
	    {
	      /*
	       * The first object on the copy area does not fit.
	       * Get a larger area
	       */

	      /* Get the real length of the fetch/copy area */

	      copyarea_length = nxobj.comm_area->length;

	      if ((-nxobj.recdes.length) > copyarea_length)
		{
		  copyarea_length = locator_copyarea_length_for_one_object (-nxobj.recdes.length);
		}
	      else
		{
		  copyarea_length += DB_PAGESIZE;
		}

	      locator_free_copy_area (nxobj.comm_area);
	      scan = S_SUCCESS;
	      break;		/* finish the for */
	    }
	  else if (scan != S_DOESNT_FIT && (scan == S_DOESNT_EXIST || lockhint->quit_on_errors == false))
	    {
	      OID_SET_NULL (&lockhint->classes[i].oid);
	      lockhint->num_classes_processed += 1;
	      scan = S_SUCCESS;
	    }
	  else
	    {
	      break;		/* Quit on errors */
	    }
	}
    }

  /* End the scan cursor */
  error_code = heap_scancache_end (thread_p, &nxobj.area_scancache);
  if (error_code != NO_ERROR)
    {
      /* There was an error.. */
      if (nxobj.mobjs != NULL)
	{
	  locator_free_copy_area (nxobj.comm_area);
	}
      lock_unlock_classes_lock_hint (thread_p, lockhint);
      return error_code;
    }

  if (scan == S_ERROR)
    {
      /* There was an error.. */
      if (nxobj.mobjs != NULL)
	{
	  locator_free_copy_area (nxobj.comm_area);
	}
      lock_unlock_classes_lock_hint (thread_p, lockhint);
      return ER_FAILED;
    }
  else if (nxobj.mobjs != NULL && nxobj.mobjs->num_objs == 0)
    {
      locator_free_copy_area (nxobj.comm_area);
    }
  else
    {
      *fetch_area = nxobj.comm_area;
    }

  if (*fetch_area != NULL)
    {
      prefetch_des.mobjs = nxobj.mobjs;
      prefetch_des.obj = &nxobj.obj;
      prefetch_des.offset = &nxobj.area_offset;
      prefetch_des.recdes = &nxobj.recdes;
      lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
    }

  if (lockhint->num_classes_processed >= lockhint->num_classes)
    {
      lock_unlock_classes_lock_hint (thread_p, lockhint);
    }

  return NO_ERROR;
}

/*
 * xlocator_assign_oid_batch () - Assign a group of permanent oids
 *
 * return:  NO_ERROR if all OK, ER_ status otherwise
 *
 *   oidset(in): LC_OIDSET describing all of the temp oids
 *
 * Note:Permanent oids are assigned to each of the temporary oids
 *              listed in the LC_OIDSET.
 */
int
xlocator_assign_oid_batch (THREAD_ENTRY * thread_p, LC_OIDSET * oidset)
{
  LC_CLASS_OIDSET *class_oidset;
  LC_OIDMAP *oid;
  int error_code = NO_ERROR;

  /* establish a rollback point in case we get an error part way through */
  log_sysop_start (thread_p);

  /* Now assign the OID's stop on the first error */
  for (class_oidset = oidset->classes; class_oidset != NULL; class_oidset = class_oidset->next)
    {
      for (oid = class_oidset->oids; oid != NULL; oid = oid->next)
	{
	  error_code =
	    xlocator_assign_oid (thread_p, &class_oidset->hfid, &oid->oid, oid->est_size, &class_oidset->class_oid,
				 NULL);
	  if (error_code != NO_ERROR)
	    {
	      goto error;
	    }
	}
    }

  /* accept the operation */
  log_sysop_attach_to_outer (thread_p);

  return error_code;

error:
  /* rollback the operation */
  log_sysop_abort (thread_p);
  return error_code;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * locator_increase_catalog_count () -
 *
 * return:
 *
 *   cls_oid(in): Class OID
 *
 * Note:Increase the 'tot_objects' counter of the CLS_INFO
 *        and do update the catalog record in-place.
 */
static void
locator_increase_catalog_count (THREAD_ENTRY * thread_p, OID * cls_oid)
{
  CLS_INFO *cls_infop = NULL;

  /* retrieve the class information */
  cls_infop = catalog_get_class_info (thread_p, cls_oid);
  if (cls_infop == NULL)
    {
      return;
    }

  if (cls_infop->ci_hfid.vfid.fileid < 0 || cls_infop->ci_hfid.vfid.volid < 0)
    {
      /* The class does not have a heap file (i.e. it has no instances); so no statistics can be obtained for this
       * class; just set 'tot_objects' field to 0. */
      /* Is it safe not to initialize the other fields of CLS_INFO? */
      cls_infop->ci_tot_objects = 0;
    }
  else
    {
      /* increase the 'tot_objects' counter */
      cls_infop->ci_tot_objects++;
    }

  /* update the class information to the catalog */
  /* NOTE that tot_objects may not be correct because changes are NOT logged. */
  (void) catalog_update_class_info (thread_p, cls_oid, cls_infop, true);

  catalog_free_class_info_and_init (cls_infop);
}

/*
 * locator_decrease_catalog_count  () -
 *
 * return:
 *
 *   cls_oid(in): Class OID
 *
 * Note: Descrease the 'tot_objects' counter of the CLS_INFO
 *        and do update the catalog record in-place.
 */
static void
locator_decrease_catalog_count (THREAD_ENTRY * thread_p, OID * cls_oid)
{
  CLS_INFO *cls_infop = NULL;

  /* retrieve the class information */
  cls_infop = catalog_get_class_info (thread_p, cls_oid);
  if (cls_infop == NULL)
    {
      return;
    }

  if (cls_infop->ci_hfid.vfid.fileid < 0 || cls_infop->ci_hfid.vfid.volid < 0)
    {
      /* The class does not have a heap file (i.e. it has no instances); so no statistics can be obtained for this
       * class; just set 'tot_objects' field to 0. */
      /* Is it an error to delete an instance with no heap file? */
      cls_infop->ci_tot_objects = 0;
    }

  /* decrease the 'tot_objects' counter */
  if (cls_infop->ci_tot_objects > 0)
    {
      cls_infop->ci_tot_objects--;
    }

  /* update the class information to the catalog */
  /* NOTE that tot_objects may not be correct because changes are NOT logged. */
  (void) catalog_update_class_info (thread_p, cls_oid, cls_infop, true);

  catalog_free_class_info_and_init (cls_infop);
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * xrepl_set_info () -
 *
 * return:
 *
 *   repl_info(in):
 */
int
xrepl_set_info (THREAD_ENTRY * thread_p, REPL_INFO * repl_info)
{
  int error_code = NO_ERROR;

  if (!LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true)
    {
      switch (repl_info->repl_info_type)
	{
	case REPL_INFO_TYPE_SBR:
	  error_code = repl_log_insert_statement (thread_p, (REPL_INFO_SBR *) repl_info->info);
	  break;
	default:
	  error_code = ER_REPL_ERROR;
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_REPL_ERROR, 1, "can't make repl sbr info");
	  break;
	}
    }

  return error_code;
}

/*
 * xrepl_log_get_append_lsa () -
 *
 * return:
 */
LOG_LSA
xrepl_log_get_append_lsa (void)
{
  return log_get_append_lsa ();
}

/*
 * xlocator_check_fk_validity () -
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   cls_oid(in):
 *   hfid(in):
 *   key_type(in):
 *   n_attrs(in):
 *   attr_ids(in):
 *   pk_cls_oid(in):
 *   pk_btid(in):
 *   fk_name(in):
 */
int
xlocator_check_fk_validity (THREAD_ENTRY * thread_p, OID * cls_oid, HFID * hfid, TP_DOMAIN * key_type, int n_attrs,
			    int *attr_ids, OID * pk_cls_oid, BTID * pk_btid, char *fk_name)
{
  HEAP_SCANCACHE scan_cache;
  HEAP_CACHE_ATTRINFO attr_info;
  OID oid;
  RECDES copy_recdes;
  DB_VALUE *key_val, tmpval;
  char midxkey_buf[DBVAL_BUFSIZE + MAX_ALIGNMENT], *aligned_midxkey_buf;
  int error_code;
  SCAN_CODE scan;
  MVCC_SNAPSHOT *mvcc_snapshot = NULL;

  /* The parent learns of this foreign key only after this check, so keep its writers out until commit. This SIX does
   * not cover the partitions of a partitioned parent: btree_check_foreign_key () locks the parent rows instead. */
  if (lock_object (thread_p, pk_cls_oid, oid_Root_class_oid, SIX_LOCK, LK_UNCOND_LOCK) != LK_GRANTED)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
  if (mvcc_snapshot == NULL)
    {
      error_code = er_errid ();
      return (error_code == NO_ERROR ? ER_FAILED : error_code);
    }

  db_make_null (&tmpval);

  aligned_midxkey_buf = PTR_ALIGN (midxkey_buf, MAX_ALIGNMENT);

  error_code = heap_scancache_start (thread_p, &scan_cache, hfid, cls_oid, false, mvcc_snapshot);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  error_code = heap_attrinfo_start (thread_p, cls_oid, n_attrs, attr_ids, &attr_info);
  if (error_code != NO_ERROR)
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
      return error_code;
    }

  OID_SET_NULL (&oid);
  oid.volid = hfid->vfid.volid;

  copy_recdes.data = NULL;
  while ((scan = heap_next (thread_p, hfid, NULL, &oid, &copy_recdes, &scan_cache, COPY,
			    HEAP_RECDES_DONT_CONSUME_RAW_BYTES)) == S_SUCCESS)
    {
      key_val =
	heap_attrinfo_generate_key (thread_p, n_attrs, attr_ids, NULL, &attr_info, &copy_recdes, &tmpval,
				    aligned_midxkey_buf, NULL, NULL, &oid);
      if (key_val == NULL)
	{
	  error_code = ER_FAILED;
	  goto end;
	}

      error_code =
	btree_check_foreign_key (thread_p, cls_oid, hfid, &oid, key_val, n_attrs, pk_cls_oid, pk_btid, fk_name);

      if (key_val == &tmpval)
	{
	  pr_clear_value (&tmpval);
	}

      if (error_code != NO_ERROR)
	{
	  goto end;
	}
    }
  if (scan == S_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
    }

end:

  (void) heap_scancache_end (thread_p, &scan_cache);
  heap_attrinfo_end (thread_p, &attr_info);

  return error_code;
}

/*
 * Note on OOS: the stored record is handed out as is (HEAP_RECDES_DONT_CONSUME_RAW_BYTES).  Both callers
 *       - CS compactdb and xlocator_upgrade_instances_domain () - consume it only through
 *       heap_attrinfo_read_dbvalues (), which resolves an OOS-backed attribute per attribute and gives a
 *       BLOB/CLOB out as the locator it is stored as.  Expanding here was wrong for those types (payload
 *       bytes are not a value of a type whose record form is a locator) and made obj->length the expanded
 *       length, so a large OOS-backed row could exceed the caller's space budget and be passed over.
 *
 * xlocator_lock_and_fetch_all () - Fetch all class instances that can be locked
 *				    in specified locked time
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   hfid(in): Heap file where the instances of the class are placed
 *   instance_lock(in): Instance lock to aquire
 *   instance_lock_timeout(in): Timeout for instance lock
 *   class_oid(in): Class identifier of the instances to fetch
 *   class_lock(in): Lock to acquire (Set as a side effect to NULL_LOCKID)
 *   nobjects(out): Total number of objects to fetch.
 *   nfetched(out): Current number of object fetched.
 *   nfailed_instance_locks(out): count failed instance locks
 *   last_oid(out): Object identifier of last fetched object
 *   fetch_area(in/out): Pointer to area where the objects are placed
 *   mvcc_snapshot(in): the snapshot to be applied in scan
 *
 */
int
xlocator_lock_and_fetch_all (THREAD_ENTRY * thread_p, const HFID * hfid, LOCK * instance_lock,
			     int *instance_lock_timeout, OID * class_oid, LOCK * class_lock, int *nobjects,
			     int *nfetched, int *nfailed_instance_locks, OID * last_oid, LC_COPYAREA ** fetch_area,
			     MVCC_SNAPSHOT * mvcc_snapshot)
{
  LC_COPYAREA_DESC prefetch_des;	/* Descriptor for decache of objects related to transaction isolation level */
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
  RECDES recdes;		/* Record descriptor for insertion */
  int offset;			/* Place to store next object in area */
  int round_length;		/* Length of object rounded to integer alignment */
  int copyarea_length;
  OID oid;
  OID prev_oid;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  int error_code = NO_ERROR;
  bool retry_current_oid;

  if (fetch_area == NULL)
    {
      return ER_FAILED;
    }
  *fetch_area = NULL;

  if (nfailed_instance_locks == NULL)
    {
      return ER_FAILED;
    }
  *nfailed_instance_locks = 0;

  if (OID_ISNULL (last_oid))
    {
      /* FIRST TIME. */

      /* Obtain the desired lock for the class scan */
      if (*class_lock != NULL_LOCK
	  && lock_object (thread_p, class_oid, oid_Root_class_oid, *class_lock, LK_UNCOND_LOCK) != LK_GRANTED)
	{
	  /*
	   * Unable to acquired lock
	   */
	  *class_lock = NULL_LOCK;
	  *nobjects = -1;
	  *nfetched = -1;

	  error_code = ER_FAILED;
	  goto error;
	}

      /* Get statistics */
      last_oid->volid = hfid->vfid.volid;
      last_oid->pageid = NULL_PAGEID;
      last_oid->slotid = NULL_SLOTID;
      /* Estimate the number of objects to be fetched */
      *nobjects = heap_estimate_num_objects (thread_p, hfid);
      *nfetched = 0;
      if (*nobjects == -1)
	{
	  error_code = ER_FAILED;
	  goto error;
	}
    }

  /* Set OID to last fetched object */
  COPY_OID (&oid, last_oid);

  /* Start a scan cursor for getting several classes */
  error_code = heap_scancache_start (thread_p, &scan_cache, hfid, class_oid, true, mvcc_snapshot);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /* Assume that the next object can fit in one page */
  copyarea_length = DB_PAGESIZE;

  while (true)
    {
      *fetch_area = locator_allocate_copy_area_by_length (copyarea_length);
      if (*fetch_area == NULL)
	{
	  (void) heap_scancache_end (thread_p, &scan_cache);
	  error_code = ER_FAILED;
	  goto error;
	}

      mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (*fetch_area);
      LC_RECDES_IN_COPYAREA (*fetch_area, &recdes);
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);
      mobjs->num_objs = 0;
      offset = 0;
      retry_current_oid = false;

      while (true)
	{
	  COPY_OID (&prev_oid, &oid);

	  if (instance_lock && (*instance_lock != NULL_LOCK))
	    {
	      int lock_result = 0;

	      scan =
		heap_next (thread_p, hfid, class_oid, &oid, &recdes, &scan_cache, COPY,
			   HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	      if (scan != S_SUCCESS)
		{
		  break;
		}

	      lock_result = lock_object (thread_p, &oid, class_oid, *instance_lock, LK_COND_LOCK);
	      if (lock_result == LK_NOTGRANTED_DUE_TIMEOUT)
		{
		  /* the request below may wait, and a lock waiter must not keep a page fixed */
		  if (scan_cache.page_watcher.pgptr != NULL)
		    {
		      pgbuf_ordered_unfix (thread_p, &scan_cache.page_watcher);
		    }

		  if (instance_lock_timeout == NULL)
		    {
		      lock_result = lock_object (thread_p, &oid, class_oid, *instance_lock, LK_UNCOND_LOCK);
		    }
		  else
		    {
		      lock_result =
			lock_object_wait_msecs (thread_p, &oid, class_oid, *instance_lock, LK_UNCOND_LOCK,
						*instance_lock_timeout);
		    }
		}

	      if (lock_result != LK_GRANTED)
		{
		  (*nfailed_instance_locks)++;
		  continue;
		}

	      scan =
		heap_get_visible_version (thread_p, &oid, class_oid, &recdes, &scan_cache, COPY, NULL_CHN,
					  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	      if (scan != S_SUCCESS)
		{
		  if (scan == S_DOESNT_FIT)
		    {
		      retry_current_oid = true;
		      break;
		    }
		  if (scan == S_ERROR && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
		    {
		      break;
		    }
		  (*nfailed_instance_locks)++;
		  continue;
		}

	    }
	  else
	    {
	      scan =
		heap_next (thread_p, hfid, class_oid, &oid, &recdes, &scan_cache, COPY,
			   HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	      if (scan != S_SUCCESS)
		{
		  break;
		}
	    }

	  /* the rows are read with their stored OOS stubs, and both callers resolve them through heap_attrinfo_* */
	  if (locator_copyarea_add_fetch (class_oid, &oid, &recdes, offset, mobjs, obj, true) != NO_ERROR)
	    {
	      scan = S_ERROR;
	      break;
	    }
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	  round_length = DB_ALIGN (recdes.length, MAX_ALIGNMENT);
#if !defined(NDEBUG)
	  /* suppress valgrind UMW error */
	  memset (recdes.data + recdes.length, 0, MIN (round_length - recdes.length, recdes.area_size - recdes.length));
#endif
	  offset += round_length;
	  recdes.data += round_length;
	  recdes.area_size -= round_length + sizeof (*obj);
	}

      if (scan != S_DOESNT_FIT || mobjs->num_objs > 0)
	{
	  break;
	}

      if (retry_current_oid)
	{
	  COPY_OID (&oid, &prev_oid);
	}

      /*
       * The first object does not fit into given copy area
       * Get a larger area
       */

      /* Get the real length of current fetch/copy area */
      copyarea_length = (*fetch_area)->length;
      locator_free_copy_area (*fetch_area);

      /*
       * If the object does not fit even when the copy area seems to be
       * large enough, increase the copy area by at least one page size.
       */

      if ((-recdes.length) > copyarea_length)
	{
	  copyarea_length = DB_ALIGN (-recdes.length, MAX_ALIGNMENT) + sizeof (*mobjs);
	}
      else
	{
	  copyarea_length += DB_PAGESIZE;
	}
    }

  if (scan == S_END)
    {
      /*
       * This is the end of the loop. Indicate the caller that no more calls
       * are needed by setting nobjects and nfetched to the same value.
       */
      error_code = heap_scancache_end (thread_p, &scan_cache);
      if (error_code != NO_ERROR)
	{
	  *nobjects = *nfetched = -1;
	  goto error;
	}

      *nfetched += mobjs->num_objs;
      *nobjects = *nfetched;
      OID_SET_NULL (last_oid);
    }
  else if (scan == S_ERROR)
    {
      /* There was an error.. */
      (void) heap_scancache_end (thread_p, &scan_cache);
      *nobjects = *nfetched = -1;
      error_code = ER_FAILED;
      goto error;
    }
  else if (mobjs->num_objs != 0)
    {
      heap_scancache_end_when_scan_will_resume (thread_p, &scan_cache);
      /* Set the last_oid.. and the number of fetched objects */
      /* obj stays at the free slot: lock_notify_isolation_incons () below appends there */
      COPY_OID (last_oid, &LC_PRIOR_ONEOBJ_PTR_IN_COPYAREA (obj)->oid);
      *nfetched += mobjs->num_objs;
      /*
       * If the guess on the number of objects to fetch was low, reset the
       * value, so that the caller continue to call us until the end of the
       * scan
       */
      if (*nobjects <= *nfetched)
	{
	  *nobjects = *nfetched + 10;
	}
    }
  else
    {
      error_code = heap_scancache_end (thread_p, &scan_cache);
      if (error_code != NO_ERROR)
	{
	  goto end;
	}
    }

  if (*fetch_area != NULL)
    {
      prefetch_des.mobjs = mobjs;
      prefetch_des.obj = &obj;
      prefetch_des.offset = &offset;
      prefetch_des.recdes = &recdes;
      lock_notify_isolation_incons (thread_p, locator_notify_decache, &prefetch_des);
    }

end:

  return error_code;

error:
  if (*class_lock != NULL_LOCK)
    {
      lock_unlock_object (thread_p, class_oid, oid_Root_class_oid, *class_lock, false);
    }
  if (*fetch_area != NULL)
    {
      locator_free_copy_area (*fetch_area);
      *fetch_area = NULL;
    }
  return error_code;
}

/*
 * xlocator_upgrade_instances_domain () - scans all instances of a class and
 *		performs an in-place domain upgrade of the specified attribute
 *		(identified by its id) from the domain found in its current
 *		stored representation to the domain found in the last
 *		representation
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in): thread context
 *   class_oid(in): class to upgrade
 *   att_id(in): attribute id within class to update
 *   check_only(in): lay out each tuple with the latest representation but write nothing
 *
 *  Note: This function is used in context of ALTER CHANGE (type change
 *	  syntax). Proper lock (SCH_M_LOCK) is assumed when this function
 *	  is reached.
 *	  The entire tuple is rewritten using the new latest representation.
 *	  With check_only, the scan reads every tuple that exists now, skipping committed deletes, and fails on the
 *	  first one that the latest representation rejects, such as a row that no longer fits in a page after a column
 *	  gains STORAGE FORCE_INLINE.
 */
int
xlocator_upgrade_instances_domain (THREAD_ENTRY * thread_p, OID * class_oid, int att_id, bool check_only)
{
  LOCK class_lock = SCH_M_LOCK;
  LOCK oid_lock = X_LOCK;
  LC_COPYAREA *fetch_area = NULL;	/* Area where objects are received */
  LC_COPYAREA_MANYOBJS *mobjs = NULL;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj = NULL;	/* Describe one object in area */
  RECDES recdes;
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_SCANCACHE upd_scancache;
  int error = NO_ERROR;
  HFID hfid;
  int nobjects = 0, nfetched = 0, i = 0;
  OID last_oid;
  bool scancache_inited = false;
  bool attrinfo_inited = false;
  int tran_index;
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  MVCCID threshold_mvccid;
  MVCC_SNAPSHOT dirty_snapshot;

  HFID_SET_NULL (&hfid);
  OID_SET_NULL (&last_oid);
  /* SCH_M_LOCK leaves no other transaction working on the class, so the dirty snapshot sees every row that exists
   * now, including rows committed after the snapshot of this transaction was taken */
  dirty_snapshot.snapshot_fnc = mvcc_satisfies_dirty;

  if (class_oid == NULL || OID_ISNULL (class_oid) || att_id < 0)
    {
      error = ER_UNEXPECTED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Unexpected argument of class OID or attribute id.");
      goto error_exit;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  nobjects = 0;
  nfetched = -1;

  error = heap_get_class_hfid (thread_p, class_oid, &hfid, NULL);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = heap_scancache_start_modify (thread_p, &upd_scancache, &hfid, class_oid, SINGLE_ROW_UPDATE, NULL);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }
  scancache_inited = true;

  tdes->lock_global_oldest_visible_mvccid ();
  threshold_mvccid = log_Gl.mvcc_table.get_global_oldest_visible ();

  /* VACUUM all cleanable heap objects before upgrading the domain */
  error = heap_vacuum_all_objects (thread_p, &upd_scancache, threshold_mvccid);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }
  attrinfo_inited = true;

  while (nobjects != nfetched)
    {
      int nfailed_instances = 0;

      error =
	xlocator_lock_and_fetch_all (thread_p, &hfid, &oid_lock, NULL, class_oid, &class_lock, &nobjects, &nfetched,
				     &nfailed_instances, &last_oid, &fetch_area, check_only ? &dirty_snapshot : NULL);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      if (nfailed_instances != 0)
	{
	  error = ER_UNEXPECTED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Some instance is not locked.");
	  goto error_exit;
	}

      if (fetch_area == NULL)
	{
	  error = ER_UNEXPECTED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Fetch area should not be NULL.");
	  goto error_exit;
	}
      mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (fetch_area);
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);

      for (i = 0; i < mobjs->num_objs; i++)
	{
	  if (obj->operation == LC_FETCH_DECACHE_LOCK)
	    {
	      /* Skip decache lock objects, they have been added by lock_notify_isolation_incons function. */
	      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	      continue;
	    }
	  LC_RECDES_TO_GET_ONEOBJ (fetch_area, obj, &recdes);

	  error = heap_attrinfo_clear_dbvalues (&attr_info);
	  if (error != NO_ERROR)
	    {
	      goto error_exit;
	    }

	  error = heap_attrinfo_read_dbvalues (thread_p, &obj->oid, &recdes, &attr_info);
	  if (error != NO_ERROR)
	    {
	      goto error_exit;
	    }

	  if (check_only)
	    {
	      /* *INDENT-OFF* */
	      heap_pending_record layout (thread_p);
	      /* *INDENT-ON* */

	      if (heap_attrinfo_prepare_record (thread_p, &attr_info, &recdes, &layout, false) != S_SUCCESS)
		{
		  ASSERT_ERROR_AND_SET (error);
		}
	    }
	  else
	    {
	      error = heap_object_upgrade_domain (thread_p, &upd_scancache, &attr_info, &obj->oid, att_id);
	    }

	  if (error != NO_ERROR)
	    {
	      goto error_exit;
	    }

	  COPY_OID (&last_oid, &obj->oid);
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	}
      if (fetch_area)
	{
	  locator_free_copy_area (fetch_area);
	  fetch_area = NULL;
	}
    }

error_exit:

  if (fetch_area)
    {
      locator_free_copy_area (fetch_area);
      fetch_area = NULL;
    }
  if (attrinfo_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  if (scancache_inited)
    {
      heap_scancache_end_modify (thread_p, &upd_scancache);
    }

  return error;
}

/*
 * xlocator_relocate_lobs () - put the LOBs of every row of a class that are in the column directories of another class
 *			       into those of the class
 *
 * return: NO_ERROR if all OK, ER_ status otherwise
 *
 *   thread_p(in): thread context
 *   class_oid(in): class whose rows are rewritten
 *
 *  Note: CBRD-27892. Used by PROMOTE PARTITION once the promoted class is not a partition anymore (see
 *	  heap_object_relocate_lobs ()). Proper lock (SCH_M_LOCK) is assumed when this function is reached, so the
 *	  dirty snapshot sees every row that exists now, including rows committed after the snapshot of this
 *	  transaction was taken. No supplemental log is appended for the rows (DDL work), and the row updates
 *	  are not replicated: the statement is (do_statement () suppresses replication while it runs). The log
 *	  applier does not relocate (do_promote_partition_list ()), so the rows on a slave keep the locators they
 *	  had, as before; the LOB files are not replicated anyway.
 */
int
xlocator_relocate_lobs (THREAD_ENTRY * thread_p, OID * class_oid)
{
  LOCK class_lock = SCH_M_LOCK;
  LOCK oid_lock = X_LOCK;
  LC_COPYAREA *fetch_area = NULL;
  LC_COPYAREA_MANYOBJS *mobjs = NULL;
  LC_COPYAREA_ONEOBJ *obj = NULL;
  RECDES recdes;
  HEAP_CACHE_ATTRINFO attr_info;
  HEAP_SCANCACHE upd_scancache;
  int error = NO_ERROR;
  HFID hfid;
  int nobjects = 0, nfetched = -1, i = 0;
  OID last_oid;
  bool scancache_inited = false;
  bool attrinfo_inited = false;
  bool has_lob = false;
  bool relocated;
  bool save_no_supplemental_log = thread_p->no_supplemental_log;
  MVCC_SNAPSHOT dirty_snapshot;

  HFID_SET_NULL (&hfid);
  OID_SET_NULL (&last_oid);
  dirty_snapshot.snapshot_fnc = mvcc_satisfies_dirty;

  if (class_oid == NULL || OID_ISNULL (class_oid))
    {
      error = ER_UNEXPECTED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Unexpected argument of class OID.");
      return error;
    }

  error = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      goto exit;
    }
  attrinfo_inited = true;

  for (i = 0; i < attr_info.num_values; i++)
    {
      DB_TYPE type = TP_DOMAIN_TYPE (attr_info.values[i].last_attrepr->domain);
      if (TP_IS_LOBFILE_TYPE (type))
	{
	  has_lob = true;
	  break;
	}
    }
  if (!has_lob)
    {
      goto exit;
    }

  error = heap_get_class_hfid (thread_p, class_oid, &hfid, NULL);
  if (error != NO_ERROR)
    {
      goto exit;
    }

  error = heap_scancache_start_modify (thread_p, &upd_scancache, &hfid, class_oid, SINGLE_ROW_UPDATE, NULL);
  if (error != NO_ERROR)
    {
      goto exit;
    }
  scancache_inited = true;

  thread_p->no_supplemental_log = true;

  while (nobjects != nfetched)
    {
      int nfailed_instances = 0;

      error =
	xlocator_lock_and_fetch_all (thread_p, &hfid, &oid_lock, NULL, class_oid, &class_lock, &nobjects, &nfetched,
				     &nfailed_instances, &last_oid, &fetch_area, &dirty_snapshot);
      if (error != NO_ERROR)
	{
	  goto exit;
	}

      if (nfailed_instances != 0)
	{
	  error = ER_UNEXPECTED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Some instance is not locked.");
	  goto exit;
	}

      if (fetch_area == NULL)
	{
	  error = ER_UNEXPECTED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "Fetch area should not be NULL.");
	  goto exit;
	}
      mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (fetch_area);
      obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);

      for (i = 0; i < mobjs->num_objs; i++)
	{
	  if (obj->operation == LC_FETCH_DECACHE_LOCK)
	    {
	      /* Skip decache lock objects, they have been added by lock_notify_isolation_incons function. */
	      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	      continue;
	    }
	  LC_RECDES_TO_GET_ONEOBJ (fetch_area, obj, &recdes);

	  error = heap_attrinfo_clear_dbvalues (&attr_info);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }

	  error = heap_attrinfo_read_dbvalues (thread_p, &obj->oid, &recdes, &attr_info);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }

	  error = heap_object_relocate_lobs (thread_p, &upd_scancache, &attr_info, &obj->oid, &relocated);
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }

	  COPY_OID (&last_oid, &obj->oid);
	  obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
	}
      locator_free_copy_area (fetch_area);
      fetch_area = NULL;
    }

exit:
  thread_p->no_supplemental_log = save_no_supplemental_log;
  if (fetch_area)
    {
      locator_free_copy_area (fetch_area);
      fetch_area = NULL;
    }
  if (attrinfo_inited)
    {
      heap_attrinfo_end (thread_p, &attr_info);
    }
  if (scancache_inited)
    {
      heap_scancache_end_modify (thread_p, &upd_scancache);
    }

  return error;
}

/*
 * locator_filter_errid() -
 *
 * return:
 *   num_ignore_error_count(in):
 *   ignore_error_list(in):
 *   error_code(in):
 */
static int
locator_filter_errid (THREAD_ENTRY * thread_p, int num_ignore_error_count, int *ignore_error_list)
{
  int i;
  int error_code;

  assert (er_errid () != NO_ERROR);
  error_code = er_errid ();

  for (i = 0; i < num_ignore_error_count; i++)
    {
      if (ignore_error_list[i] == error_code)
	{
	  er_clear ();
	  return NO_ERROR;
	}
    }
  return error_code;
}

/*
 * locator_get_partition_scancache () - setup a cache for repeated operations
 *					which require partition pruning
 * return : PRUNING_SCAN_CACHE on success, NULL on error
 * pcontext (in)  : pruning context
 * class_oid (in) : OID of the pruned partition
 * hfid (in)	  : HFID of the pruned partition
 * op_type (in)	  : operation type
 * has_function_indexes (in)  : true if function indexes should be cached
 */
PRUNING_SCAN_CACHE *
locator_get_partition_scancache (PRUNING_CONTEXT * pcontext, const OID * class_oid, const HFID * hfid, int op_type,
				 bool has_function_indexes)
{
  PRUNING_SCAN_CACHE *scan_cache = NULL;
  int error_code = NO_ERROR;

  scan_cache = partition_get_scancache (pcontext, class_oid);
  if (scan_cache != NULL)
    {
      /* already cached, return it */
      return scan_cache;
    }

  /* create a new one and cache it */
  scan_cache = partition_new_scancache (pcontext);
  if (scan_cache == NULL)
    {
      return NULL;
    }
  error_code = locator_start_force_scan_cache (pcontext->thread_p, &scan_cache->scan_cache, hfid, class_oid, op_type);
  if (error_code != NO_ERROR)
    {
      return NULL;
    }

  scan_cache->is_scan_cache_started = true;

  if (has_function_indexes)
    {
      HEAP_CACHE_ATTRINFO attr_info;

      error_code = heap_attrinfo_start (pcontext->thread_p, class_oid, -1, NULL, &attr_info);
      if (error_code != NO_ERROR)
	{
	  return NULL;
	}
      scan_cache->n_indexes = attr_info.last_classrepr->n_indexes;
      error_code =
	heap_init_func_pred_unpack_info (pcontext->thread_p, &attr_info, class_oid, &scan_cache->func_index_pred);
      heap_attrinfo_end (pcontext->thread_p, &attr_info);
      if (error_code != NO_ERROR)
	{
	  scan_cache->n_indexes = 0;
	  scan_cache->func_index_pred = NULL;
	  return NULL;
	}
    }

  return scan_cache;
}

/*
 * locator_area_op_to_pruning_type () - get pruning_type operation from
 *					locator area operation
 * return: pruning type
 * op (in)	    : locator operation
 */
static int
locator_area_op_to_pruning_type (LC_COPYAREA_OPERATION op)
{
  switch (op)
    {
    case LC_FLUSH_INSERT:
    case LC_FLUSH_UPDATE:
    case LC_FLUSH_DELETE:
    case LC_FLUSH_INSERT_OOS:
    case LC_FLUSH_INSERT_INTERNAL_LOB:
      return DB_NOT_PARTITIONED_CLASS;

    case LC_FLUSH_INSERT_PRUNE:
    case LC_FLUSH_UPDATE_PRUNE:
      return DB_PARTITIONED_CLASS;

    case LC_FLUSH_INSERT_PRUNE_VERIFY:
    case LC_FLUSH_UPDATE_PRUNE_VERIFY:
      return DB_PARTITION_CLASS;

    default:
      assert (false);
      return 0;
    }
  return 0;
}

/*
 * locator_incr_num_transient_classnames - increase number
 *
 * return:
 *
 *   tran_index(in):
 *
 */
static void
locator_incr_num_transient_classnames (int tran_index)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_TDES (tran_index);
  /* ignore ER_LOG_UNKNOWN_TRANINDEX : It may be detected somewhere else. */
  if (tdes != NULL)
    {
      assert (tdes->num_transient_classnames >= 0);
      tdes->num_transient_classnames += 1;
    }
}

/*
 * locator_decr_num_transient_classnames - decrease number
 *
 * return:
 *
 *   tran_index(in):
 *
 * NOTE:
 */
static void
locator_decr_num_transient_classnames (int tran_index)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_TDES (tran_index);
  /* ignore ER_LOG_UNKNOWN_TRANINDEX : It may be detected somewhere else. */
  if (tdes != NULL)
    {
      tdes->num_transient_classnames -= 1;
      assert (tdes->num_transient_classnames >= 0);
    }
}

/*
 * locator_get_num_transient_classnames -
 *
 * return:
 *
 *   tran_index(in):
 *
 * NOTE:
 */
static int
locator_get_num_transient_classnames (int tran_index)
{
  LOG_TDES *tdes;

  tdes = LOG_FIND_TDES (tran_index);
  /* ignore ER_LOG_UNKNOWN_TRANINDEX : It may be detected somewhere else. */
  if (tdes != NULL)
    {
      assert (tdes->num_transient_classnames >= 0);
      return tdes->num_transient_classnames;
    }
  else
    {
      return 1;			/* someone exists */
    }
}

/*
 * locator_is_exist_class_name_entry -
 *
 * return:
 *
 *   entry(in):
 *
 * NOTE: debugging function
 */
static bool
locator_is_exist_class_name_entry (THREAD_ENTRY * thread_p, LOCATOR_CLASSNAME_ENTRY * entry)
{
#if !defined(NDEBUG)
  int check_own;

  check_own = csect_check_own (thread_p, CSECT_LOCATOR_SR_CLASSNAME_TABLE);
  assert (check_own >= 1);
#endif

  if (entry != NULL && entry->e_current.action == LC_CLASSNAME_EXIST)
    {
      assert (entry->e_name != NULL);
      assert (entry->e_tran_index == NULL_TRAN_INDEX);

      assert (!OID_ISNULL (&entry->e_current.oid));
      assert (heap_does_exist (thread_p, oid_Root_class_oid, &entry->e_current.oid));

      assert (LSA_ISNULL (&entry->e_current.savep_lsa));
      assert (entry->e_current.prev == NULL);

      return true;
    }

  return false;
}

/*
 * xchksum_insert_repl_log_and_demote_table_lock -
 *
 * return: error code
 *
 *   repl_info(in):
 *
 * NOTE: insert replication log and demote the read lock of the table
 */
int
xchksum_insert_repl_log_and_demote_table_lock (THREAD_ENTRY * thread_p, REPL_INFO * repl_info, const OID * class_oidp)
{
  LOG_TDES *tdes;
  int error = NO_ERROR;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1,
	      LOG_FIND_THREAD_TRAN_INDEX (thread_p));

      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  /* need to start a topop to make sure the repl log is inserted in a correct order */
  log_sysop_start (thread_p);

  repl_start_flush_mark (thread_p);

  error = xrepl_set_info (thread_p, repl_info);

  repl_end_flush_mark (thread_p, false);

  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      log_sysop_abort (thread_p);
    }
  else
    {
      /* manually append repl info */
      log_append_repl_info (thread_p, tdes);

      log_sysop_commit (thread_p);
    }

#if defined (SERVER_MODE)
  /* demote S-lock to IS-lock to allow blocking writers to resume. This will not hurt transactional consistencies of
   * checksumdb. */
  lock_demote_read_class_lock_for_checksumdb (thread_p, tdes->tran_index, class_oidp);

  assert (lock_get_object_lock (class_oidp, oid_Root_class_oid) == IS_LOCK);
#endif /* SERVER_MODE */

  return error;
}

/*
 * locator_rv_redo_rename () - Dummy logical redo function that does nothing.
 *
 * return	 : NO_ERROR
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
locator_rv_redo_rename (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  /* Does nothing on recovery. */
  return NO_ERROR;
}

/*
 * redistribute_partition_data () - redistribute partition data
 *
 * return : error code
 *
 * thread_p (in)      :
 * class_oid (in)     : parent class OID
 * no_oids (in)	      : number of OIDs in the list (promoted partitions)
 * oid_list (in)      : partition OID list (promoted partitions)
 */
static int
redistribute_partition_data (THREAD_ENTRY * thread_p, OID * class_oid, int no_oids, OID * oid_list)
{
  int error = NO_ERROR;
  int i = 0;
  RECDES recdes;
  HFID hfid, class_hfid;
  OID inst_oid;
  SCAN_CODE scan = S_SUCCESS;
  VPID vpid;
  PGBUF_WATCHER old_page_watcher;
  PGSLOTID slotid;
  HEAP_SCANCACHE parent_scan_cache, scan_cache;
  PRUNING_CONTEXT pcontext;
  bool is_scan_end = false;
  bool is_parent_scancache_started = false;
  bool is_part_scancache_started = false;
  bool is_pcontext_inited = false;
  int force_count = -1;
  OID oid;
  OID cls_oid;
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  MVCCID threshold_mvccid = MVCCID_NULL;
  MVCC_REC_HEADER mvcc_rec_header;
  bool insert_index_keys;

  assert (tdes != NULL);

  PGBUF_INIT_WATCHER (&old_page_watcher, PGBUF_ORDERED_RANK_UNDEFINED, PGBUF_ORDERED_NULL_HFID);
  /* exit: checks scan_cache.page_watcher even when no partition scan has been started yet */
  PGBUF_INIT_WATCHER (&scan_cache.page_watcher, PGBUF_ORDERED_RANK_UNDEFINED, PGBUF_ORDERED_NULL_HFID);

  error = heap_get_class_hfid (thread_p, class_oid, &class_hfid, NULL);
  if (error != NO_ERROR)
    {
      goto exit;
    }

  /* start scan cache for insert on parent class */
  error = heap_scancache_start_modify (thread_p, &parent_scan_cache, &class_hfid, class_oid, SINGLE_ROW_INSERT, NULL);
  if (error != NO_ERROR)
    {
      goto exit;
    }
  is_parent_scancache_started = true;

  /* initialize pruning context for parent class */
  (void) partition_init_pruning_context (&pcontext);
  error = partition_load_pruning_context (thread_p, class_oid, DB_PARTITIONED_CLASS, &pcontext);
  if (error != NO_ERROR)
    {
      goto exit;
    }
  is_pcontext_inited = true;

  recdes.data = NULL;

  tdes->lock_global_oldest_visible_mvccid ();
  threshold_mvccid = log_Gl.mvcc_table.get_global_oldest_visible ();

  for (i = 0; i < no_oids; i++)
    {
      if (OID_ISNULL (&oid_list[i]))
	{
	  goto exit;
	}

      error = heap_get_class_hfid (thread_p, &oid_list[i], &hfid, NULL);
      if (error != NO_ERROR)
	{
	  goto exit;
	}

      PGBUF_INIT_WATCHER (&old_page_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hfid);

      error = heap_scancache_start (thread_p, &scan_cache, &hfid, &oid_list[i], false, NULL);
      if (error != NO_ERROR)
	{
	  goto exit;
	}
      is_part_scancache_started = true;

      /* VACUUM all cleanable heap objects before upgrading the domain */
      error = heap_vacuum_all_objects (thread_p, &scan_cache, threshold_mvccid);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit;
	}

      /* start with first OID of the first page */
      vpid.volid = hfid.vfid.volid;
      vpid.pageid = hfid.hpgid;
      is_scan_end = false;
      while (!is_scan_end)
	{
	  if (scan_cache.page_watcher.pgptr == NULL)
	    {
	      error =
		pgbuf_ordered_fix (thread_p, &vpid, OLD_PAGE_PREVENT_DEALLOC, PGBUF_LATCH_WRITE,
				   &scan_cache.page_watcher);
	      if (old_page_watcher.pgptr != NULL)
		{
		  pgbuf_ordered_unfix (thread_p, &old_page_watcher);
		}
	      if (error != NO_ERROR)
		{
		  goto exit;
		}
	    }

	  if (heap_page_is_bestspace (thread_p, scan_cache.page_watcher.pgptr))
	    {
	      error = heap_vpid_next (thread_p, &hfid, scan_cache.page_watcher.pgptr, &vpid);
	      if (error != NO_ERROR)
		{
		  goto exit;
		}

	      /* keep latch on current page until the next page is fixed */
	      pgbuf_replace_watcher (thread_p, &scan_cache.page_watcher, &old_page_watcher);

	      if (VPID_ISNULL (&vpid))
		{
		  /* no more pages in the current heap file */
		  is_scan_end = true;
		}
	      continue;
	    }

	  slotid = 0;
	  while (true)
	    {
	      /* get next record */
	      scan = spage_next_record (scan_cache.page_watcher.pgptr, &slotid, &recdes, PEEK);
	      if (scan == S_ERROR)
		{
		  error = ER_FAILED;
		  goto exit;
		}
	      else if (scan == S_END)
		{
		  /* move to next page */
		  error = heap_vpid_next (thread_p, &hfid, scan_cache.page_watcher.pgptr, &vpid);
		  if (error != NO_ERROR)
		    {
		      goto exit;
		    }

		  /* keep latch on current page until the next page is fixed */
		  pgbuf_replace_watcher (thread_p, &scan_cache.page_watcher, &old_page_watcher);

		  if (VPID_ISNULL (&vpid))
		    {
		      /* no more pages in the current heap file */
		      is_scan_end = true;
		    }
		  break;
		}

	      if (slotid == HEAP_HEADER_AND_CHAIN_SLOTID)
		{
		  /* skip the header */
		  continue;
		}

	      if (recdes.type != REC_HOME && recdes.type != REC_BIGONE && recdes.type != REC_RELOCATION)
		{
		  continue;
		}

	      inst_oid.pageid = vpid.pageid;
	      inst_oid.volid = vpid.volid;
	      inst_oid.slotid = slotid;

	      recdes.data = NULL;

	      if (heap_get_visible_version
		  (thread_p, &inst_oid, &oid_list[i], &recdes, &scan_cache, COPY, NULL_CHN,
		   HEAP_RECDES_DONT_CONSUME_RAW_BYTES) != S_SUCCESS)
		{
		  error = ER_FAILED;
		  goto exit;
		}

	      if (or_mvcc_get_header (&recdes, &mvcc_rec_header) != NO_ERROR)
		{
		  error = ER_FAILED;
		  goto exit;
		}
	      /* A deleted version is copied with its delete MVCCID but gets no index key. The insert would add a live
	       * key, and no delete log on the new partition lets vacuum remove it: scans would return the deleted row,
	       * and the key would outlive the heap record once vacuum removes it. The same DELID test makes the heap
	       * insert log the record with RVHF_MVCC_REDISTRIBUTE (is_redistribute_insert_with_delid).
	       * One snapshot still sees such a row: a REPEATABLE READ snapshot of the redistributing transaction taken
	       * before the delete committed. Until that transaction ends, its heap scans return the row and its index
	       * scans do not. Other snapshots, and every snapshot after it commits, agree. */
	      insert_index_keys = !MVCC_IS_HEADER_DELID_VALID (&mvcc_rec_header);

	      /* *INDENT-OFF* */
              heap_pending_record prepared (thread_p);
	      if (heap_oos_begin_insert_publication (thread_p) != S_SUCCESS)
		{
		  error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
		  goto exit;
		}
	      error = heap_prepare_oos_record (thread_p, &oid_list[i], &recdes, &prepared);
	      if (error != NO_ERROR)
		{
		  goto exit;
		}
	      RECDES local_record = prepared.get_recdes ();
              RECDES *write_record = &local_record;
	      /* *INDENT-ON* */

	      /* No supplemental log for insert is appended due to DDL statement */
	      thread_p->no_supplemental_log = true;

	      /* make sure that pruning does not change the given class OID */
	      COPY_OID (&cls_oid, class_oid);
	      error =
		locator_insert_force (thread_p, &class_hfid, &cls_oid, &oid, write_record, insert_index_keys,
				      SINGLE_ROW_INSERT, &parent_scan_cache, &force_count, DB_PARTITIONED_CLASS,
				      &pcontext, NULL, UPDATE_INPLACE_OLD_MVCCID, NULL, LC_FORCE_FLAG_NONE, false,
				      &prepared);

	      thread_p->no_supplemental_log = false;

	      if (error != NO_ERROR)
		{
		  goto exit;
		}
	    }
	}

      if (old_page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &old_page_watcher);
	}
      if (is_part_scancache_started == true)
	{
	  (void) heap_scancache_end (thread_p, &scan_cache);
	  is_part_scancache_started = false;
	}
    }

exit:
  if (error != NO_ERROR)
    {
      (void) heap_oos_begin_insert_publication (thread_p);
    }
  if (old_page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &old_page_watcher);
    }
  if (scan_cache.page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &scan_cache.page_watcher);
    }
  if (is_parent_scancache_started == true)
    {
      (void) heap_scancache_end (thread_p, &parent_scan_cache);
    }
  if (is_part_scancache_started == true)
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
    }
  if (is_pcontext_inited == true)
    {
      partition_clear_pruning_context (&pcontext);
    }

  return error;
}

/*
 * xlocator_redistribute_partition_data () - redistribute partition data
 *
 * return : error code
 *
 * thread_p (in)      :
 * class_oid (in)     : parent class OID
 * no_oids (in)	      : number of OIDs in the list (promoted partitions)
 * oid_list (in)      : partition OID list (promoted partitions)
 */
int
xlocator_redistribute_partition_data (THREAD_ENTRY * thread_p, OID * class_oid, int no_oids, OID * oid_list)
{
  return redistribute_partition_data (thread_p, class_oid, no_oids, oid_list);
}

/*
 * locator_get_settled_last_version () - Read the locked object's last version and its MVCC header
 *
 * return	       : S_SUCCESS or S_SUCCESS_CHN_UPTODATE on success.
 * thread_p (in)       :
 * context (in/out)    : Heap get context.
 * is_mvcc_class (in)  : False when MVCC does not apply, and then no header is read.
 * recdes_header (out) : MVCC header of the version read.
 * lock_acquired (in/out) : whether we hold the row's lock; cleared when it was handed to the owner and lost
 * transient (in)      : whether that lock request was counted transient
 * lock_mode (in)      : the lock the caller asked for on the row, for the lock wait diagnostics
 *
 * Note: settled means no delete is left undecided. A deleter holds no row lock and may still roll back,
 *	 so it is waited out and the version read again; our row lock bounds that to one owner, which stamps the row
 *	 again only if we hand it the row.
 */
static SCAN_CODE
locator_get_settled_last_version (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, bool is_mvcc_class,
				  MVCC_REC_HEADER * recdes_header, bool * lock_acquired, bool transient, LOCK lock_mode)
{
  SCAN_CODE scan = S_SUCCESS;
#if defined (SERVER_MODE)
  MVCCID owner_mvccid;		/* the transaction still deciding the last version, if there is one */
#endif /* SERVER_MODE */

  while (true)
    {
      if (context->recdes_p != NULL)
	{
	  scan = heap_get_last_version (thread_p, context);
	  if (scan != S_SUCCESS && scan != S_SUCCESS_CHN_UPTODATE)
	    {
	      return scan;
	    }
	}

      if (!is_mvcc_class)
	{
	  return scan;
	}

      if (context->recdes_p == NULL || scan == S_SUCCESS_CHN_UPTODATE)
	{
	  if (heap_prepare_get_context (thread_p, context, false, LOG_WARNING_IF_DELETED) != S_SUCCESS)
	    {
	      return S_ERROR;
	    }
	  if (heap_get_mvcc_header (thread_p, context, recdes_header) != S_SUCCESS)
	    {
	      return S_ERROR;
	    }
	}
      else if (or_mvcc_get_header (context->recdes_p, recdes_header) != NO_ERROR)
	{
	  return S_ERROR;
	}

#if defined (SERVER_MODE)
      /* Settle both stamps, a deleter's delete id and an updater's insert id.  Either owner holds its MVCCID
       * self-lock before the stamp is visible, so the wait below is a real wait. */
      owner_mvccid = locator_header_writer (thread_p, recdes_header);

      if (owner_mvccid != MVCCID_NULL)
	{
	  /* read while the page the stamp was seen on is still fixed: see lock_get_tran_wake_generation () */
	  LK_STAMP_SEEN seen =
	    { owner_mvccid, lock_get_tran_wake_generation (), {*context->oid_p, *context->class_oid_p, lock_mode}
	  };
	  LK_HELD_ROW held = { context->oid_p, context->class_oid_p, transient, false };

	  if (context->scan_cache != NULL && context->scan_cache->cache_last_fix_page
	      && context->home_page_watcher.pgptr != NULL)
	    {
	      /* Prevent caching home page watcher in scan_cache: the wait below must not hold a page fixed. */
	      pgbuf_ordered_unfix (thread_p, &context->home_page_watcher);
	    }
	  heap_clean_get_context (thread_p, context);
	  if (logtb_wait_for_tran_end_on_row (thread_p, &seen, (*lock_acquired) ? &held : NULL) != NO_ERROR)
	    {
	      if (held.lost)
		{
		  *lock_acquired = false;
		}
	      return S_ERROR;
	    }
	  assert (!*lock_acquired || lock_get_object_lock (context->class_oid_p, oid_Root_class_oid) == BU_LOCK
		  || lock_get_object_lock (context->oid_p, context->class_oid_p) >= S_LOCK);

	  /* committed or rolled back, read the header again; it may name another owner */
	  scan = heap_prepare_get_context (thread_p, context, false, LOG_WARNING_IF_DELETED);
	  if (scan != S_SUCCESS)
	    {
	      return scan;
	    }
	  continue;
	}
#endif /* SERVER_MODE */

      return scan;
    }
}

/*
 * locator_has_isolation_conflict () - Is modifying the locked object an isolation conflict?
 *
 * return	       : True on conflict, false otherwise.
 * thread_p (in)       :
 * context (in)	       : Heap get context.
 * recdes_header (in)  : MVCC header of the version to be modified.
 * conflict_scan (out) : S_DOESNT_EXIST for a version that is gone, S_ERROR (error set) for a conflict.
 *			 Written only on conflict.
 */
static bool
locator_has_isolation_conflict (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, MVCC_REC_HEADER * recdes_header,
				SCAN_CODE * conflict_scan)
{
  /* Check REPEATABLE READ/SERIALIZABLE isolation restrictions. */
  if (logtb_find_current_isolation (thread_p) > TRAN_READ_COMMITTED
      && logtb_check_class_for_rr_isolation_err (context->class_oid_p))
    {
      /* In these isolation levels, the transaction is not allowed to modify an object that was already
       * modified by other transactions. This would be true if last version matched the visible version.
       *
       * TODO: We already know here that this last row version is not deleted. It would be enough to just
       * check whether the insert MVCCID is considered active relatively to transaction's snapshot.
       */
      MVCC_SNAPSHOT *tran_snapshot = logtb_get_mvcc_snapshot (thread_p);
      MVCC_SATISFIES_SNAPSHOT_RESULT snapshot_res;

      assert (tran_snapshot != NULL && tran_snapshot->snapshot_fnc != NULL);
      snapshot_res = tran_snapshot->snapshot_fnc (thread_p, recdes_header, tran_snapshot);
      if (snapshot_res == TOO_OLD_FOR_SNAPSHOT)
	{
	  /* Not visible. */
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, context->oid_p->volid,
		  context->oid_p->pageid, context->oid_p->slotid);
	  *conflict_scan = S_DOESNT_EXIST;
	  return true;
	}
      else if (snapshot_res == TOO_NEW_FOR_SNAPSHOT)
	{
	  /* Trying to modify a version already modified by concurrent transaction, which is an isolation conflict.
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MVCC_SERIALIZABLE_CONFLICT, 0);
	  *conflict_scan = S_ERROR;
	  return true;
	}
      else if (MVCC_IS_HEADER_DELID_VALID (recdes_header))
	{
	  /* Trying to modify version deleted by concurrent transaction, which is an isolation conflict. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MVCC_SERIALIZABLE_CONFLICT, 0);
	  *conflict_scan = S_ERROR;
	  return true;
	}
      /* Last version is also visible version and it is not deleted. Fall through. */
    }

  if (MVCC_IS_HEADER_DELID_VALID (recdes_header))
    {
      *conflict_scan = S_DOESNT_EXIST;
      return true;
    }

  return false;
}

/*
 * locator_last_version_is_ours () - Whether the object's last version carries this transaction's own, still
 *				     active insert id
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   context(in/out): heap get context; given back unfixed, as it was on entry
 *   ours(out): true when the last version was inserted by this transaction and is not yet visible to all
 *
 * Note: any other writer settles on our MVCCID self-lock before touching a row we stamped, so while it stands we
 *	are the row's only writer and need no row lock while only writers hold it; asking for it would queue us
 *	behind a writer that waits on us.  A holder that read the row with S has decided on it and is waited for,
 *	even while it waits to upgrade to X and after the upgrade is granted.
 */
static int
locator_last_version_is_ours (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, bool * ours)
{
  MVCC_REC_HEADER header;
  SCAN_CODE scan;
  int error_code;

  scan = locator_peek_last_header (thread_p, context, &header);
  if (scan == S_ERROR && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }
  if (scan != S_SUCCESS)
    {
      /* gone since: not ours, and the read after the lock decides */
      er_clear ();
    }
  *ours = (scan == S_SUCCESS && MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (&header)
	   && logtb_is_current_mvccid (thread_p, MVCC_GET_INSID (&header)));
  return NO_ERROR;
}

/*
 * locator_lock_object_unless_ours () - Lock an object unconditionally, or pass it without the lock when its last
 *					version is ours and only writers hold it
 *   return: LK_GRANTED; LK_NOTGRANTED_HELD_BY_WRITERS when passed; otherwise the lock failed
 *   thread_p(in): thread entry
 *   context(in/out): heap get context of the object; given back unfixed
 *   lock_mode(in): lock mode
 *   transient(in): whether the request ends with the statement rather than the transaction
 *   owner_bypass_ok(in): whether an object we stamped may be passed; see locator_last_version_is_ours ()
 *
 * Note: the lock may block, so the caller holds no page latch other than the context's.
 */
int
locator_lock_object_unless_ours (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, LOCK lock_mode, bool transient,
				 bool owner_bypass_ok)
{
  bool ours = false;

  if (owner_bypass_ok)
    {
      if (locator_last_version_is_ours (thread_p, context, &ours) != NO_ERROR)
	{
	  return LK_NOTGRANTED_DUE_ERROR;
	}
      if (ours && lock_is_held_only_by_writers (thread_p, context->oid_p, context->class_oid_p))
	{
	  return LK_NOTGRANTED_HELD_BY_WRITERS;
	}
    }

  if (context->scan_cache != NULL && context->scan_cache->cache_last_fix_page
      && context->home_page_watcher.pgptr != NULL)
    {
      /* do not leave the home page cached in scan_cache: the lock below may block */
      pgbuf_ordered_unfix (thread_p, &context->home_page_watcher);
    }
  heap_clean_get_context (thread_p, context);

  if (ours)
    {
      /* a writer queued before us would wait on our stamp once granted: go ahead of it */
      return lock_object_ahead_of_waiters (thread_p, context->oid_p, context->class_oid_p, lock_mode, transient);
    }
  if (transient)
    {
      return lock_object_transient (thread_p, context->oid_p, context->class_oid_p, lock_mode, LK_UNCOND_LOCK);
    }
  return lock_object (thread_p, context->oid_p, context->class_oid_p, lock_mode, LK_UNCOND_LOCK);
}

/*
 * locator_version_is_ours () - Whether a version was inserted by this transaction, still active
 *   return: the answer; also true where no MVCC version can tell, in SA mode and for a class without MVCC, whose rows
 *	     a transaction changes in place
 *   thread_p(in): thread entry
 *   class_oid(in): class of the object
 *   header(in): the version's MVCC header
 */
static bool
locator_version_is_ours (THREAD_ENTRY * thread_p, const OID * class_oid, const MVCC_REC_HEADER * header)
{
#if defined (SERVER_MODE)
  return (mvcc_is_mvcc_disabled_class (class_oid)
	  || (MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (header)
	      && logtb_is_current_mvccid (thread_p, MVCC_GET_INSID (header))));
#else /* SERVER_MODE */
  return true;
#endif /* SERVER_MODE */
}

/*
 * locator_object_is_ours () - Whether the object's last version is this transaction's; see locator_version_is_ours ()
 *   return: error code
 *   thread_p(in): thread entry
 *   oid(in): object identifier
 *   class_oid(in): class of the object
 *   class_hfid(in): heap of the class
 *   is_ours(out): the answer; also true for a row that cannot be read, the side that keeps its lock to commit
 */
int
locator_object_is_ours (THREAD_ENTRY * thread_p, const OID * oid, const OID * class_oid, const HFID * class_hfid,
			bool * is_ours)
{
#if defined (SERVER_MODE)
  HEAP_SCANCACHE scan_cache;
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER header;
  OID class_oid_local = *class_oid;
  SCAN_CODE scan;
  int error = NO_ERROR;
#endif /* SERVER_MODE */

  *is_ours = true;

#if defined (SERVER_MODE)
  if (mvcc_is_mvcc_disabled_class (class_oid))
    {
      return NO_ERROR;
    }

  (void) heap_scancache_quick_start_with_class_hfid (thread_p, &scan_cache, class_hfid);
  heap_init_get_context (thread_p, &context, oid, &class_oid_local, NULL, &scan_cache, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  scan = heap_prepare_get_context (thread_p, &context, false, LOG_WARNING_IF_DELETED);
  if (scan == S_SUCCESS)
    {
      scan = heap_get_mvcc_header (thread_p, &context, &header);
    }
  if (scan == S_SUCCESS)
    {
      *is_ours = locator_version_is_ours (thread_p, class_oid, &header);
    }
  else if (scan == S_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  heap_clean_get_context (thread_p, &context);
  heap_scancache_end (thread_p, &scan_cache);

  return error;
#else /* SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

/*
 * locator_lock_and_get_object_internal () - Internal function: aquire lock and return object
 *
 * return : Scan code; S_SUCCESS_CHN_UPTODATE from heap_get_last_version () is preserved to the caller.
 * thread_p (in)   :
 * context (in/out): Heap get context .
 * lock_mode (in)  : Type of lock.
 * transient (in)  : Whether the request ends with the statement rather than the transaction.
 * owner_bypass_ok (in) : Whether a row this transaction stamped may be touched again without the row lock; not
 *			  for a client fetch, which caches the lock it asked for.
 * lock_acquired_p (out) : Whether this call took the lock and still holds it; may be NULL.
 * mvcc_header_p (out) : The settled last version's MVCC header on success; may be NULL.
 *
 * NOTE: Caller must handle the cleanup of context
 */
static SCAN_CODE
locator_lock_and_get_object_internal (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, LOCK lock_mode,
				      bool transient, bool owner_bypass_ok, bool * lock_acquired_p,
				      MVCC_REC_HEADER * mvcc_header_p)
{
  SCAN_CODE scan = S_SUCCESS;
  bool lock_acquired = false;
  int granted;
  MVCC_REC_HEADER recdes_header = MVCC_REC_HEADER_INITIALIZER;
  bool is_mvcc_class;
  int (*lock_fn) (THREAD_ENTRY *, const OID *, const OID *, LOCK, int) =
    (transient ? lock_object_transient : lock_object);

  assert (context != NULL);
  assert (context->oid_p != NULL && !OID_ISNULL (context->oid_p));
  assert (context->class_oid_p != NULL && !OID_ISNULL (context->class_oid_p));
  assert (lock_mode > NULL_LOCK);	/* this is not the appropriate function for NULL_LOCK */
  assert (context->scan_cache != NULL);

  if (lock_acquired_p != NULL)
    {
      *lock_acquired_p = false;
    }

  is_mvcc_class = !mvcc_is_mvcc_disabled_class (context->class_oid_p);

  /* try to lock the object conditionally, if it fails unfix page watchers and try unconditionally.  In between, a
   * last version we stamped ourselves may be touched without the row lock; see locator_last_version_is_ours (). */

  if (lock_fn (thread_p, context->oid_p, context->class_oid_p, lock_mode, LK_COND_LOCK) == LK_GRANTED)
    {
      lock_acquired = true;
    }
  else
    {
      granted = locator_lock_object_unless_ours (thread_p, context, lock_mode, transient,
						 owner_bypass_ok && is_mvcc_class);
      if (granted != LK_GRANTED && granted != LK_NOTGRANTED_HELD_BY_WRITERS)
	{
	  goto error;
	}

      /* not granted because only writers hold it: there is nothing to give back */
      lock_acquired = (granted == LK_GRANTED);

      /* Prepare for getting record again. Since pages have been unlatched, others may have changed them */
      scan = heap_prepare_get_context (thread_p, context, false, LOG_WARNING_IF_DELETED);
      if (scan != S_SUCCESS)
	{
	  goto error;
	}
    }

  assert (OID_IS_ROOTOID (context->class_oid_p) || lock_mode == S_LOCK || lock_mode == X_LOCK);

  scan = locator_get_settled_last_version (thread_p, context, is_mvcc_class, &recdes_header, &lock_acquired, transient,
					   lock_mode);
  if (scan != S_SUCCESS && scan != S_SUCCESS_CHN_UPTODATE)
    {
      goto error;
    }

  if (is_mvcc_class && locator_has_isolation_conflict (thread_p, context, &recdes_header, &scan))
    {
      goto error;
    }

  if (lock_acquired_p != NULL)
    {
      *lock_acquired_p = lock_acquired;
    }
  if (mvcc_header_p != NULL)
    {
      *mvcc_header_p = recdes_header;
    }
  return scan;

error:

  if (scan == S_ERROR)
    {
      /* Caller should handle error setting for other scan codes e.g. S_DOESNT_EXIST, S_DOESNT_FIT. */
      ASSERT_ERROR ();
    }

  if (lock_acquired)
    {
      /* undo the request we just made, with its count if it was transient */
      if (transient)
	{
	  lock_unlock_object_transient (thread_p, context->oid_p, context->class_oid_p, lock_mode);
	}
      else
	{
	  lock_unlock_object_donot_move_to_non2pl (thread_p, context->oid_p, context->class_oid_p, lock_mode);
	}
    }

  return (scan != S_SUCCESS && scan != S_SUCCESS_CHN_UPTODATE) ? scan : S_ERROR;
}

/*
 * locator_get_last_version_locked_at_select () - Read the last version of an object the select phase locked
 *
 * return	   : SCAN_CODE, as locator_lock_and_get_object_with_evaluation () returns it.
 * thread_p (in)   :
 * oid (in)	   : Object OID.
 * class_oid (in/out) : Class OID; read from the object's page when null.
 * recdes (out)	   : Record descriptor; the record is copied.
 * scan_cache (in) : Heap scan cache.
 * recdes_consumption_policy (in) : Whether the caller consumes the returned raw RECDES bytes.
 *
 * Note: the lock is not asked for again, but the version is settled and checked as on the locking path: the owner
 *	 of the last version passes the lock, and a REPLACE's lock comes from a lookup that settles nothing.
 */
static SCAN_CODE
locator_get_last_version_locked_at_select (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
					   HEAP_SCANCACHE * scan_cache,
					   HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy)
{
  HEAP_GET_CONTEXT context;
  MVCC_REC_HEADER recdes_header = MVCC_REC_HEADER_INITIALIZER;
  SCAN_CODE scan = S_SUCCESS;
  bool is_mvcc_class;
  bool found_version;
  bool lock_offered = false;	/* the select phase's lock is not handed to the owner (lock_hand_row_to_owner ()); a cycle
				 * through the owner's deferred wake is broken by the detector instead */
  int err = NO_ERROR;

  assert (scan_cache != NULL && recdes != NULL && class_oid != NULL);

  if (heap_scan_cache_allocate_area (thread_p, scan_cache, DB_PAGESIZE * 2) != NO_ERROR)
    {
      return S_ERROR;
    }
  heap_init_get_context (thread_p, &context, oid, class_oid, recdes, scan_cache, COPY, NULL_CHN,
			 recdes_consumption_policy);

  if (OID_ISNULL (class_oid))
    {
      err = heap_prepare_object_page (thread_p, oid, &context.home_page_watcher, context.latch_mode);
      if (err != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  heap_clean_get_context (thread_p, &context);
	  return err == ER_HEAP_UNKNOWN_OBJECT ? S_DOESNT_EXIST : S_ERROR;
	}
      if (heap_get_class_oid_from_page (thread_p, context.home_page_watcher.pgptr, class_oid) != NO_ERROR)
	{
	  heap_clean_get_context (thread_p, &context);
	  return S_DOESNT_EXIST;
	}
    }

  is_mvcc_class = !mvcc_is_mvcc_disabled_class (class_oid);
  scan = locator_get_settled_last_version (thread_p, &context, is_mvcc_class, &recdes_header, &lock_offered, false,
					   X_LOCK);
  found_version = (scan == S_SUCCESS || scan == S_SUCCESS_CHN_UPTODATE);
  if (found_version && is_mvcc_class)
    {
      (void) locator_has_isolation_conflict (thread_p, &context, &recdes_header, &scan);
    }
  heap_clean_get_context (thread_p, &context);

  return scan;
}

/*
 * locator_lock_and_get_object_with_evaluation () - Get MVCC object version for delete/update and check reevaluation.
 *
 * return	       : SCAN_CODE.
 * thread_p (in)       : Thread entry.
 * oid (in)	       : Object OID.
 * class_oid (in)      : Class OID.
 * recdes (out)	       : Record descriptor.
 * scan_cache (in)     : Heap scan cache.
 * ispeeking (in)      : PEEK or COPY.
 * old_chn (in)	       : CHN of known record data.
 * mvcc_reev_data (in) : MVCC reevaluation data.
 * (obsolete) non_ex_handling_type (in): - LOG_ERROR_IF_DELETED: write the
 *				ER_HEAP_UNKNOWN_OBJECT error to log
 *                            - LOG_WARNING_IF_DELETED: set only warning
 * owner_bypass_ok (in) : see locator_lock_and_get_object_internal ().
 * recdes_consumption_policy (in) : Whether the caller consumes the returned raw RECDES bytes.
 *
 * Note: This function will lock the object with X_LOCK. This lock type should correspond to delete/update operations.
 */
SCAN_CODE
locator_lock_and_get_object_with_evaluation (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
					     HEAP_SCANCACHE * scan_cache, int ispeeking, int old_chn,
					     MVCC_REEV_DATA * mvcc_reev_data,
					     NON_EXISTENT_HANDLING non_ex_handling_type, bool transient,
					     bool owner_bypass_ok,
					     HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy)
{
  HEAP_GET_CONTEXT context;
  SCAN_CODE scan = S_SUCCESS;
  RECDES recdes_local = RECDES_INITIALIZER;
  MVCC_REC_HEADER mvcc_header = MVCC_REC_HEADER_INITIALIZER;
  DB_LOGICAL ev_res = V_UNKNOWN;	/* Re-evaluation result. */
  OID class_oid_local = OID_INITIALIZER;
  LOCK lock_mode = X_LOCK;
  bool lock_acquired = false;	/* whether the internal call took the row lock */
  int err = NO_ERROR;

  if (mvcc_reev_data != NULL)
    {
      /* Reset per row: the data is the statement's, and a row the snapshot sees leaves below without a verdict. */
      mvcc_reev_data->filter_result = V_TRUE;
    }

  if (recdes == NULL && mvcc_reev_data != NULL)
    {
      /* only for reevaluation: a copy when there is a cache to copy into, so that the page is let go before the
       * conditions and assignments are evaluated again */
      recdes = &recdes_local;
      ispeeking = (scan_cache != NULL) ? COPY : PEEK;
      old_chn = NULL_CHN;
    }

  if (class_oid == NULL)
    {
      class_oid = &class_oid_local;
    }

  if (scan_cache && ispeeking == COPY && recdes != NULL)
    {
      /* Allocate an area to hold the object. Assume that the object will fit in two pages for not better estimates. */
      if (heap_scan_cache_allocate_area (thread_p, scan_cache, DB_PAGESIZE * 2) != NO_ERROR)
	{
	  return S_ERROR;
	}
    }
  heap_init_get_context (thread_p, &context, oid, class_oid, recdes, scan_cache, ispeeking, old_chn,
			 recdes_consumption_policy);

  /* get class_oid if it is unknown */
  if (OID_ISNULL (class_oid))
    {
      err = heap_prepare_object_page (thread_p, oid, &context.home_page_watcher, context.latch_mode);
      if (err != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  heap_clean_get_context (thread_p, &context);

	  /* for non existent object, return S_DOESNT_EXIST and let the caller handle the case */
	  return err == ER_HEAP_UNKNOWN_OBJECT ? S_DOESNT_EXIST : S_ERROR;
	}
      if (heap_get_class_oid_from_page (thread_p, context.home_page_watcher.pgptr, class_oid) != NO_ERROR)
	{
	  heap_clean_get_context (thread_p, &context);
	  return S_DOESNT_EXIST;
	}
    }

  scan =
    locator_lock_and_get_object_internal (thread_p, &context, lock_mode, transient, owner_bypass_ok, &lock_acquired,
					  NULL);

  /* perform reevaluation */
  if (mvcc_reev_data != NULL && (scan == S_SUCCESS || scan == S_SUCCESS_CHN_UPTODATE))
    {
      if (scan == S_SUCCESS_CHN_UPTODATE)
	{
	  /* PEEK record */
	  scan = heap_get_record_data_when_all_ready (thread_p, &context);
	  assert (scan == S_SUCCESS);
	}

      if (or_mvcc_get_header (recdes, &mvcc_header) != NO_ERROR)
	{
	  scan = S_ERROR;
	  goto exit;
	}
      mvcc_reev_data->last_version_is_ours = locator_version_is_ours (thread_p, class_oid, &mvcc_header);

      if (scan_cache->mvcc_snapshot)
	{
	  MVCC_SATISFIES_SNAPSHOT_RESULT snapshot_res;

	  snapshot_res = scan_cache->mvcc_snapshot->snapshot_fnc (thread_p, &mvcc_header, scan_cache->mvcc_snapshot);
	  if (snapshot_res == SNAPSHOT_SATISFIED
	      && !(mvcc_reev_data->type == REEV_DATA_UPDDEL && mvcc_reev_data->upddel_reev_data->must_recompute))
	    {
	      /* Skip the re-evaluation if last version is visible. It should be the same as the visible version
	       * which was already evaluated. */
	      goto exit;
	    }
	}
      if (ispeeking == COPY && scan == S_SUCCESS)
	{
	  /* The last version is another transaction's and the row was copied: the reevaluation may run a subquery or
	   * a stored procedure (a condition, the right side of an assignment), which starts with no heap page held
	   * (CBRD-28426). A fixed scan's cache keeps its page; its block evaluates nothing that waits. */
	  heap_clean_get_context (thread_p, &context);
	}
      ev_res = locator_mvcc_reev_cond_and_assignment (thread_p, scan_cache, mvcc_reev_data, &mvcc_header, oid, recdes);
      if (ev_res != V_TRUE)
	{
	  /* did not pass the evaluation or error occurred - unlock object, if this call took it */
	  if (lock_acquired && transient)
	    {
	      lock_unlock_object_transient (thread_p, oid, class_oid, lock_mode);
	    }
	  else if (lock_acquired)
	    {
	      lock_unlock_object_donot_move_to_non2pl (thread_p, oid, class_oid, lock_mode);
	    }
	}
      switch (ev_res)
	{
	case V_TRUE:
	  /* Object was locked and passed re-evaluation. Get record. */
	  goto exit;
	case V_ERROR:
	  /* Error. */
	  assert (er_errid () != NO_ERROR);
	  scan = S_ERROR;
	  goto exit;
	case V_FALSE:
	case V_UNKNOWN:
	  /* Record didn't pass re-evaluation. Return S_SUCCESS and let the caller handle the case. */
	  goto exit;
	default:
	  /* Unhandled. */
	  assert_release (false);
	  scan = S_ERROR;
	  goto exit;
	}

    }

exit:
  heap_clean_get_context (thread_p, &context);
  return scan;
}

/*
 * locator_get_object () - Retrieve heap objects and decide the type of lock according to the operation type
 *
 * return	  : Scan code.
 * thread_p (in)  : Thread entry.
 * oid (in)       : Object identifier.
 * class_oid (in) : Class oid.
 * recdes (out)	  : Record descriptor.
 * scan_cache (in): Scan cache.
 * op_type (in)	  : Requested type of operation.
 * lock_mode (in) : Lock type, see note.
 * ispeeking (in) : Peek record or copy.
 * recdes_consumption_policy (in) : Whether the caller consumes the returned raw RECDES bytes.
 *
 * Note: This function should be used when class_oid is unknown, which is required to decide lock_mode;
 *       When lock_mode is known, a more appropriate function is recommended.
 *
 *	 op_type and lock_mode exclude each other according to class type:
 *	    - root class    : lock_mode is considered, op_type is ignored
 *	    - instance class: op_type is considered, a new lock_mode is used (according to op_type)
 */
SCAN_CODE
locator_get_object (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, RECDES * recdes,
		    HEAP_SCANCACHE * scan_cache, SCAN_OPERATION_TYPE op_type, LOCK lock_mode, int ispeeking, int chn,
		    HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy)
{
  SCAN_CODE scan_code;
  OID class_oid_local = OID_INITIALIZER;
  HEAP_GET_CONTEXT context;
  int err;

  /* decide the type of lock before anything */

  assert (oid != NULL && !OID_ISNULL (oid));

  if (class_oid == NULL)
    {
      /* mandatory to decide the lock type */
      class_oid = &class_oid_local;
    }

  if (scan_cache && ispeeking == COPY && recdes != NULL)
    {
      /* Allocate an area to hold the object. Assume that the object will fit in two pages for not better estimates. */
      if (heap_scan_cache_allocate_area (thread_p, scan_cache, DB_PAGESIZE * 2) != NO_ERROR)
	{
	  return S_ERROR;
	}
    }

  heap_init_get_context (thread_p, &context, oid, class_oid, recdes, scan_cache, ispeeking, chn,
			 recdes_consumption_policy);

  /* get class_oid if it is unknown */
  if (OID_ISNULL (class_oid))
    {
      err = heap_prepare_object_page (thread_p, oid, &context.home_page_watcher, context.latch_mode);
      if (err != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  heap_clean_get_context (thread_p, &context);

	  /* for non existent object, return S_DOESNT_EXIST and let the caller handle the case */
	  return err == ER_HEAP_UNKNOWN_OBJECT ? S_DOESNT_EXIST : S_ERROR;
	}
      if (heap_get_class_oid_from_page (thread_p, context.home_page_watcher.pgptr, class_oid) != NO_ERROR)
	{
	  heap_clean_get_context (thread_p, &context);
	  return S_DOESNT_EXIST;
	}
    }

  /* decide lock_mode according to class_oid and op_type */
  if (!OID_IS_ROOTOID (class_oid))
    {
      if (op_type == S_SELECT && !mvcc_is_mvcc_disabled_class (class_oid))
	{
	  /* S_SELECT and mvcc class */
	  lock_mode = NULL_LOCK;
	}
      else if (op_type == S_DELETE || op_type == S_UPDATE)
	{
	  assert (lock_mode > S_LOCK);
	  lock_mode = X_LOCK;
	}
      else
	{
	  /* S_SELECT and non-mvcc class || S_SELECT_WITH_LOCK */
	  assert (op_type == S_SELECT || op_type == S_SELECT_WITH_LOCK);
	  if (lock_mode > S_LOCK)
	    {
	      assert (false);
	      lock_mode = X_LOCK;
	    }
	  else
	    {
	      lock_mode = S_LOCK;
	    }
	}
    }

  if (op_type == S_SELECT && lock_mode == NULL_LOCK)
    {
      /* No locking */
      scan_code = heap_get_visible_version_internal (thread_p, &context, false);
    }
  else
    {
      /* Locking */
      scan_code = locator_lock_and_get_object_internal (thread_p, &context, lock_mode, false, false, NULL, NULL);
    }

  heap_clean_get_context (thread_p, &context);

  return scan_code;
}


/*
 * locator_lock_and_get_object () - Get MVCC object version for delete/update.
 *
 * return	       : SCAN_CODE.
 * thread_p (in)       : Thread entry.
 * oid (in)	       : Object OID.
 * class_oid (in)      : Class OID.
 * recdes (out)	       : Record descriptor.
 * scan_cache (in)     : Heap scan cache.
 * ispeeking (in)      : PEEK or COPY.
 * old_chn (in)	       : CHN of known record data.
 * mvcc_reev_data (in) : MVCC reevaluation data.
 * (obsolete) non_ex_handling_type (in): - LOG_ERROR_IF_DELETED: write the
 *				ER_HEAP_UNKNOWN_OBJECT error to log
 *                            - LOG_WARNING_IF_DELETED: set only warning
 * transient (in)      : whether this request is one the statement gives back when it ends
 * recdes_consumption_policy (in) : Whether the caller consumes the returned raw RECDES bytes.
 * mvcc_header (out)   : the settled last version's MVCC header on success; may be NULL
 */
SCAN_CODE
locator_lock_and_get_object (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, RECDES * recdes,
			     HEAP_SCANCACHE * scan_cache, LOCK lock, int ispeeking, int old_chn,
			     NON_EXISTENT_HANDLING non_ex_handling_type, bool transient, bool owner_bypass_ok,
			     HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy, MVCC_REC_HEADER * mvcc_header)
{
  HEAP_GET_CONTEXT context;
  SCAN_CODE scan_code;

  if (scan_cache && ispeeking == COPY && recdes != NULL)
    {
      /* Allocate an area to hold the object. Assume that the object will fit in two pages for not better estimates. */
      if (heap_scan_cache_allocate_area (thread_p, scan_cache, DB_PAGESIZE * 2) != NO_ERROR)
	{
	  return S_ERROR;
	}
    }

  heap_init_get_context (thread_p, &context, oid, class_oid, recdes, scan_cache, ispeeking, old_chn,
			 recdes_consumption_policy);
  scan_code =
    locator_lock_and_get_object_internal (thread_p, &context, lock, transient, owner_bypass_ok, NULL, mvcc_header);
  heap_clean_get_context (thread_p, &context);
  return scan_code;
}

/*
 * locator_mvcc_reev_cond_and_assignment () -
 *
 *   return: DB_LOGICAL
 *   thread_p(in): thread entry
 *   scan_cache(in):
 *   mvcc_reev_data_p(in/out):
 *   mvcc_header_p(in):
 *   curr_row_version_oid_p(in):
 *   recdes(in):
 */
/* TODO: We need to reevaluate relation between primary key * and foreign key. */
static DB_LOGICAL
locator_mvcc_reev_cond_and_assignment (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache,
				       MVCC_REEV_DATA * mvcc_reev_data_p, MVCC_REC_HEADER * mvcc_header_p,
				       const OID * curr_row_version_oid_p, RECDES * recdes)
{
  DB_LOGICAL ev_res = V_TRUE;

  if (mvcc_reev_data_p == NULL)
    {
      return ev_res;
    }

  assert (mvcc_header_p != NULL && curr_row_version_oid_p != NULL);

  ev_res = V_TRUE;
  if (!MVCC_IS_REC_INSERTED_BY_ME (thread_p, mvcc_header_p)
      || (mvcc_reev_data_p->type == REEV_DATA_UPDDEL && mvcc_reev_data_p->upddel_reev_data->must_recompute))
    {
      switch (mvcc_reev_data_p->type)
	{
	case REEV_DATA_SCAN:
	  ev_res = locator_mvcc_reevaluate_filters (thread_p, mvcc_reev_data_p->select_reev_data,
						    curr_row_version_oid_p, recdes);
	  mvcc_reev_data_p->filter_result = ev_res;
	  break;

	case REEV_DATA_UPDDEL:
	  ev_res =
	    locator_mvcc_reev_cond_assigns (thread_p, &scan_cache->node.class_oid, curr_row_version_oid_p, scan_cache,
					    recdes, mvcc_reev_data_p->upddel_reev_data);
	  mvcc_reev_data_p->filter_result = ev_res;
	  break;

	default:
	  break;
	}
    }
  else
    {
      mvcc_reev_data_p->filter_result = V_TRUE;
    }

  return ev_res;
}

/*
 * locator_mvcc_reev_reads_other_row () - does the reevaluation read a row other than the one being updated?
 *   return: true if one does
 *   mvcc_reev_data(in): the statement's reevaluation data
 *   oid(in): the row being updated
 */
static bool
locator_mvcc_reev_reads_other_row (const MVCC_UPDDEL_REEV_DATA * mvcc_reev_data, const OID * oid)
{
  const UPDDEL_MVCC_COND_REEVAL *reev;
  const OID *inst_oid;
  int idx;

  for (reev = mvcc_reev_data->mvcc_cond_reev_list; reev != NULL; reev = reev->next)
    {
      inst_oid = reev->inst_oid;
      if (reev != mvcc_reev_data->curr_upddel && inst_oid != NULL && !OID_ISNULL (inst_oid) && !OID_EQ (inst_oid, oid))
	{
	  return true;
	}
    }
  for (idx = 0; mvcc_reev_data->curr_extra_assign_reev != NULL && idx < mvcc_reev_data->curr_extra_assign_cnt; idx++)
    {
      inst_oid = mvcc_reev_data->curr_extra_assign_reev[idx]->inst_oid;
      if (inst_oid != NULL && !OID_ISNULL (inst_oid) && !OID_EQ (inst_oid, oid))
	{
	  return true;
	}
    }
  return false;
}

/*
 * locator_mvcc_reev_cond_assigns () - reevaluates conditions and assignments
 *				    at update/delete stage of an UPDATE/DELETE
 *				    statement
 *   return: result of reevaluation
 *   thread_p(in): thread entry
 *   class_oid(in): OID of the class that triggered reevaluation
 *   oid(in) : The OID of the latest version of record that triggered
 *	       reevaluation
 *   scan_cache(in): scan_cache
 *   recdes(in): Record descriptor that will contain the updated/deleted record
 *   mvcc_reev_data(in): The structure that contains data needed for
 *			 reevaluation
 *
 *  Note: the current transaction already acquired X-LOCK on oid parameter
 *	    before calling this function. If the condition returns false then
 *	    the lock must be released by the caller.
 *	  The function reevaluates entire condition: key range, key filter and
 *	    data filter.
 *	  This function allocates memory for recdes and deallocates it if it
 *	    was already allocated for previous reevaluated record. After last
 *	    reevaluation this memory must be deallocated by one of its callers
 *	    (e.g. qexec_execute_update).
 */
static DB_LOGICAL
locator_mvcc_reev_cond_assigns (THREAD_ENTRY * thread_p, OID * class_oid, const OID * oid, HEAP_SCANCACHE * scan_cache,
				RECDES * recdes, MVCC_UPDDEL_REEV_DATA * mvcc_reev_data)
{
  DB_LOGICAL ev_res = V_TRUE;
  UPDDEL_MVCC_COND_REEVAL *mvcc_cond_reeval = NULL;
  int idx;

  /* reevaluate condition for each class involved into */
  for (mvcc_cond_reeval = mvcc_reev_data->mvcc_cond_reev_list; mvcc_cond_reeval != NULL;
       mvcc_cond_reeval = mvcc_cond_reeval->next)
    {
      ev_res =
	locator_mvcc_reeval_scan_filters (thread_p, oid, scan_cache, recdes, mvcc_cond_reeval,
					  mvcc_reev_data->curr_upddel == mvcc_cond_reeval);
      if (ev_res != V_TRUE)
	{
	  goto end;
	}
    }

  if (mvcc_reev_data->new_recdes == NULL && !mvcc_reev_data->caller_builds_record)
    {
      /* Seems that the caller wants to reevaluate only the condition */
      goto end;
    }

  /* A row other than the one being updated is read with PEEK under a scan cache ended before the assignments run,
   * so they must not read it.  The parser locks such an UPDATE at select (pt_to_upd_del_query (),
   * pt_upd_del_reevaluates_at_force ()). */
  if (locator_mvcc_reev_reads_other_row (mvcc_reev_data, oid))
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      ev_res = V_ERROR;
      goto end;
    }

  /* reload data from classes involved only in right side of assignments (not in condition) */
  if (mvcc_reev_data->curr_extra_assign_reev != NULL)
    {
      for (idx = 0; idx < mvcc_reev_data->curr_extra_assign_cnt; idx++)
	{
	  mvcc_cond_reeval = mvcc_reev_data->curr_extra_assign_reev[idx];
	  ev_res = locator_mvcc_reeval_scan_filters (thread_p, oid, scan_cache, recdes, mvcc_cond_reeval, false);
	  if (ev_res != V_TRUE)
	    {
	      goto end;
	    }
	}
    }

  /* after reevaluation perform assignments */
  if (mvcc_reev_data->curr_assigns != NULL)
    {
      UPDATE_MVCC_REEV_ASSIGNMENT *assign = mvcc_reev_data->curr_assigns;
      int rc;
      DB_VALUE *dbval = NULL;
      HEAP_ATTRVALUE *value;

      if (heap_attrinfo_clear_dbvalues (mvcc_reev_data->curr_attrinfo) != NO_ERROR)
	{
	  ev_res = V_ERROR;
	  goto end;
	}
      for (; assign != NULL; assign = assign->next)
	{
	  const UPDATE_ASSIGNMENT *plan = assign->assignment;
	  if (assign->constant != NULL)
	    {
	      rc = heap_attrinfo_set_converted (oid, assign->att_id, assign->constant, mvcc_reev_data->curr_attrinfo,
						plan->domain, plan->value_type, plan->conv);
	    }
	  else
	    {
	      if (fetch_peek_dbval (thread_p, assign->regu_right, mvcc_reev_data->vd, (OID *) class_oid, (OID *) oid,
				    NULL, &dbval) != NO_ERROR)
		{
		  ev_res = V_ERROR;
		  goto end;
		}
	      rc = heap_attrinfo_set_converted (oid, assign->att_id, dbval, mvcc_reev_data->curr_attrinfo, plan->domain,
						plan->value_type, plan->conv);
	    }
	  if (rc != NO_ERROR)
	    {
	      ev_res = V_ERROR;
	      goto end;
	    }

	  /* the select phase checked NOT NULL (cons_pred) on the values it computed, not on these */
	  value = heap_attrvalue_locate (assign->att_id, mvcc_reev_data->curr_attrinfo);
	  if (value != NULL && value->last_attrepr != NULL && value->last_attrepr->is_notnull
	      && DB_IS_NULL (&value->dbvalue))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NULL_CONSTRAINT_VIOLATION, 0);
	      ev_res = V_ERROR;
	      goto end;
	    }
	}

      mvcc_reev_data->recomputed = true;

      if (mvcc_reev_data->caller_builds_record)
	{
	  goto end;
	}

      /* TO DO - reuse already allocated area */
      if (mvcc_reev_data->copyarea != NULL)
	{
	  locator_free_copy_area (mvcc_reev_data->copyarea);
	  mvcc_reev_data->new_recdes->data = NULL;
	  mvcc_reev_data->new_recdes->area_size = 0;
	}
      mvcc_reev_data->copyarea =
	locator_allocate_copy_area_by_attr_info (thread_p, mvcc_reev_data->curr_attrinfo, recdes,
						 mvcc_reev_data->new_recdes, -1, LOB_FLAG_INCLUDE_LOBFILE);
      if (mvcc_reev_data->copyarea == NULL)
	{
	  ev_res = V_ERROR;
	  goto end;
	}
    }

end:

  return ev_res;
}

/*
 * locator_mvcc_reeval_scan_filters () - reevaluates conditions for a scan table
 *				    at update/delete stage of an UPDATE/DELETE
 *				    statement
 *   return: result of reevaluation
 *   thread_p(in): thread entry
 *   oid(in) : The OID of the latest version of record that triggered
 *	       reevaluation
 *   scan_cache(in): scan_cache
 *   recdes(in): Record descriptor of the record to be updated/deleted.
 *   mvcc_cond_reeval(in): The structure that contains data needed for
 *			   reevaluation
 *   is_upddel(in): true if current scan is updated/deleted when reevaluation
 *		    occured.
 *
 *  Note: The current transaction already acquired X-LOCK on oid parameter
 *	    before calling this function. If the condition returns false then
 *	    the lock must be released by the caller.
 *	  The function reevaluates entire condition: key range, key filter and
 *	    data filter.
 */
static DB_LOGICAL
locator_mvcc_reeval_scan_filters (THREAD_ENTRY * thread_p, const OID * oid, HEAP_SCANCACHE * scan_cache,
				  RECDES * recdes, UPDDEL_MVCC_COND_REEVAL * mvcc_cond_reeval, bool is_upddel)
{
  OID *cls_oid = NULL;
  const OID *oid_inst = NULL;
  MVCC_SCAN_REEV_DATA scan_reev;
  RECDES temp_recdes = RECDES_INITIALIZER, *recdesp = NULL;
  HEAP_SCANCACHE local_scan_cache;
  bool scan_cache_inited = false;
  SCAN_CODE scan_code;
  DB_LOGICAL ev_res = V_TRUE;

  cls_oid = &mvcc_cond_reeval->cls_oid;
  if (!is_upddel)
    {
      /* Not the spec being updated/deleted: re-read its own row, not the target's. */
      oid_inst = mvcc_cond_reeval->inst_oid;
      if (oid_inst == NULL || OID_ISNULL (oid_inst))
	{
	  /* the plan flagged this class for reevaluation but the scan bound no row of it to re-read.  The
	   * caller asserts an error is set on V_ERROR, so say what went wrong rather than return silently. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  ev_res = V_ERROR;
	  goto end;
	}

      if (OID_EQ (oid_inst, oid))
	{
	  /* The row being updated/deleted, reached through another spec -- a class only an assignment reads, or the
	   * other side of a self join: recdes is its locked last version. */
	  recdesp = recdes;
	}
      else
	{
	  /* Another row, never locked, so its last version may be uncommitted: read it under the statement's
	   * snapshot, as the select phase did.  The select phase found it, so the read cannot come back empty. */
	  recdesp = &temp_recdes;
	  if (heap_scancache_quick_start_with_class_hfid (thread_p, &local_scan_cache, &mvcc_cond_reeval->cls_hfid)
	      != NO_ERROR)
	    {
	      ev_res = V_ERROR;
	      goto end;
	    }
	  scan_cache_inited = true;
	  local_scan_cache.mvcc_snapshot = logtb_get_mvcc_snapshot (thread_p);
	  /* the row is copied: its page is let go at once, not kept in the cache while the filters below are evaluated */
	  local_scan_cache.cache_last_fix_page = false;

	  /* record is consumed only through the attribute layer for MVCC reevaluation (CBRD-26847) */
	  scan_code =
	    heap_get_visible_version (thread_p, oid_inst, NULL, recdesp, &local_scan_cache, COPY, NULL_CHN,
				      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (scan_code != S_SUCCESS)
	    {
	      ev_res = V_ERROR;
	      goto end;
	    }
	}
    }
  else
    {
      /* the class to be updated/deleted */
      recdesp = recdes;
      oid_inst = mvcc_cond_reeval->inst_oid;
    }

  if (mvcc_cond_reeval->rest_attrs->num_attrs != 0)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, oid_inst, recdesp, mvcc_cond_reeval->rest_attrs->attr_cache) !=
	  NO_ERROR)
	{
	  ev_res = V_ERROR;
	  goto end;
	}

      if (fetch_val_list (thread_p, mvcc_cond_reeval->rest_regu_list, NULL, cls_oid, (OID *) oid_inst, NULL, PEEK)
	  != NO_ERROR)
	{
	  ev_res = V_ERROR;
	  goto end;
	}
    }

  if (mvcc_cond_reeval->range_filter.scan_pred != NULL || mvcc_cond_reeval->key_filter.scan_pred != NULL
      || mvcc_cond_reeval->data_filter.scan_pred != NULL)
    {
      /* evaluate conditions */
      scan_reev.set_filters (*mvcc_cond_reeval);
      scan_reev.qualification = &mvcc_cond_reeval->qualification;
      ev_res = locator_mvcc_reevaluate_filters (thread_p, &scan_reev, oid_inst, recdesp);
    }

end:
  if (scan_cache_inited)
    {
      if (heap_scancache_end (thread_p, &local_scan_cache) != NO_ERROR)
	{
	  ev_res = V_ERROR;
	}
    }

  return ev_res;
}

/*
 * locator_mvcc_reevaluate_filters () - reevaluates key range, key filter and data filter predicates
 *   return: result of reevaluation
 *   thread_p(in): thread entry
 *   mvcc_reev_data(in): The structure that contains data needed for reevaluation
 *   oid(in) : The record that was modified by other transactions and is involved in filters.
 *   recdes(in): Record descriptor that will contain the record
 */
static DB_LOGICAL
locator_mvcc_reevaluate_filters (THREAD_ENTRY * thread_p, MVCC_SCAN_REEV_DATA * mvcc_reev_data, const OID * oid,
				 RECDES * recdes)
{
  FILTER_INFO *filter;
  DB_LOGICAL ev_res = V_TRUE;

  filter = mvcc_reev_data->range_filter;
  if (filter != NULL && filter->scan_pred != NULL && filter->scan_pred->pred_expr != NULL)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, oid, recdes, filter->scan_attrs->attr_cache) != NO_ERROR)
	{
	  return V_ERROR;
	}
      ev_res = (*filter->scan_pred->pr_eval_fnc) (thread_p, filter->scan_pred->pred_expr, filter->val_descr,
						  (OID *) oid);
      ev_res = update_logical_result (thread_p, ev_res, NULL);
      if (ev_res != V_TRUE)
	{
	  return ev_res;
	}
    }

  filter = mvcc_reev_data->key_filter;
  if (filter != NULL && filter->scan_pred != NULL && filter->scan_pred->pred_expr != NULL)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, oid, recdes, filter->scan_attrs->attr_cache) != NO_ERROR)
	{
	  return V_ERROR;
	}
      ev_res = (*filter->scan_pred->pr_eval_fnc) (thread_p, filter->scan_pred->pred_expr, filter->val_descr,
						  (OID *) oid);
      ev_res = update_logical_result (thread_p, ev_res, NULL);
      if (ev_res != V_TRUE)
	{
	  return ev_res;
	}
    }

  filter = mvcc_reev_data->data_filter;
  if (filter != NULL && filter->scan_pred != NULL && filter->scan_pred->pred_expr != NULL)
    {
      ev_res = eval_data_filter (thread_p, (OID *) oid, recdes, NULL, filter);
      ev_res = update_logical_result (thread_p, ev_res, (int *) mvcc_reev_data->qualification);
    }

  return ev_res;
}

/*
 * locator_decide_operation_type () - returns the operation type that corresponds to the provided lock mode.
 *
 * return	  : operation type
 * lock_mode (in) : lock_mode
 */
SCAN_OPERATION_TYPE
locator_decide_operation_type (LOCK lock_mode, LC_FETCH_VERSION_TYPE fetch_version_type)
{
  SCAN_OPERATION_TYPE op_type;

  if (lock_mode == NULL_LOCK)
    {
      /* for non-mvcc classes, corresponding lock for S_SELECT is S_LOCK;
       * this inconsistency should be acceptable, as the operation type is ignored anyway for non-mvcc classes */
      op_type = S_SELECT;
    }
  else if (lock_mode <= S_LOCK)
    {
      op_type = S_SELECT_WITH_LOCK;
    }
  else
    {
      op_type = S_DELETE;
      /* equivalent to S_UPDATE */
    }

  if (lock_mode > NULL_LOCK && lock_mode <= S_LOCK
      && (fetch_version_type == LC_FETCH_MVCC_VERSION || fetch_version_type == LC_FETCH_CURRENT_VERSION))
    {
      /* In this situation, the operation type must be changed to S_SELECT.
       * The final lock mode will be decided when class type will be known */
      assert (op_type == S_SELECT_WITH_LOCK);
      op_type = S_SELECT;
    }

  return op_type;
}

/*
 * locator_get_lock_mode_from_op_type () - returns the lock mode that corresponds to the provided operation type.
 *
 * return	  : lock mode
 * lock_mode (in) : operation type
 */
LOCK
locator_get_lock_mode_from_op_type (SCAN_OPERATION_TYPE op_type)
{
  switch (op_type)
    {
    case S_SELECT:
    case S_SELECT_WITH_LOCK:
      /* S_LOCK -> will be converted to NULL_LOCK for mvcc classes */
      return S_LOCK;
    case S_UPDATE:
    case S_DELETE:
      return X_LOCK;
    default:
      assert (false);
      return NA_LOCK;
    }
}

int
xlocator_demote_class_lock (THREAD_ENTRY * thread_p, const OID * class_oid, LOCK lock, LOCK * ex_lock)
{
  return lock_demote_class_lock (thread_p, class_oid, lock, ex_lock);
}

/*
 * locator_bulk_use_page_logging () - Can the bulk page-fill loop log one page image instead of a record per row?
 *   return: true unless logical replication is on: its applier navigates by each row's own heap record LSA
 *
 * Without the page image the loop still batches page allocation and skips the per-row MVCC id and lock.
 */
static bool
locator_bulk_use_page_logging (THREAD_ENTRY * thread_p, OID * class_oid)
{
  return !log_does_allow_replication ();
}

// *INDENT-OFF*
int
locator_multi_insert_force (THREAD_ENTRY * thread_p, HFID * hfid, OID * class_oid,
			    cubmem::vector<heap_pending_record> &recdes,
			    int has_index, int op_type,
			    HEAP_SCANCACHE * scan_cache, int *force_count, int pruning_type, PRUNING_CONTEXT * pcontext,
			    FUNC_PRED_UNPACK_INFO * func_preds, UPDATE_INPLACE_STYLE force_in_place, bool dont_check_fk)
{
  const bool use_page_logging = locator_bulk_use_page_logging (thread_p, class_oid);
  int error_code = NO_ERROR;
  size_t accumulated_records_size = 0;
  size_t heap_max_page_size;
  OID dummy_oid;
  cubmem::vector<RECDES> recdes_array (cubmem::req_heap_id (SHMEM_ID_HEAP_CACHE));
  HEAP_VPID_VECTOR heap_pages_array (cubmem::req_heap_id (SHMEM_ID_HEAP_CACHE));
  RECDES local_record;
  bool has_BU_lock = lock_has_lock_on_object (class_oid, oid_Root_class_oid, BU_LOCK);
  int force_flags = ((has_BU_lock ? LC_FORCE_FLAG_HAS_BU_LOCK : LC_FORCE_FLAG_NONE)
		     | (dont_check_fk ? LC_FORCE_FLAG_DONT_CHECK_FK : LC_FORCE_FLAG_NONE));
  size_t record_overhead = SPAGE_SLOT_SIZE;

  // Early-out
  if (recdes.size () == 0)
    {
      // Nothing to insert.
      return NO_ERROR;
    }

  *force_count = 0;

  assert (pruning_type == DB_NOT_PARTITIONED_CLASS && HA_DISABLED ());
  scan_cache->cache_last_fix_page = false;
  if (scan_cache->page_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix_and_init (thread_p, scan_cache->page_watcher.pgptr, &scan_cache->page_watcher);
    }

  PGBUF_WATCHER home_hint_p;
  PGBUF_INIT_WATCHER (&home_hint_p, PGBUF_ORDERED_HEAP_NORMAL, hfid);
  try
    {
      /* OOS lookup fixes the heap header; finish it before latching a bulk data page. */
      for (auto &row : recdes)
	{
	  RECDES pending = row.get_recdes ();
	  error_code = heap_oos_finalize_record (thread_p, class_oid, &pending, &row);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	  row.record ().set_type (pending.type);
	}
      /* The OOS values of every row are logged before the first row's heap record and its supplemental record, so the
       * supplemental log of a row must not point cdc back at them (LOG_SUPPLEMENT_OOS_REF): it copies them instead. */
      for (cubthread::entry::oos_published_ref &published : thread_p->oos_oids)
	{
	  LSA_SET_NULL (&published.log_lsa);
	}

      // Take into account the unfill factor of the heap file.
      heap_max_page_size = heap_nonheader_page_capacity () * (1.0f - prm_get_float_value (PRM_ID_HF_UNFILL_FACTOR));

      for (size_t i = 0; i < recdes.size (); i++)
	{
	  local_record = recdes[i].get_recdes ();
	  // Loop until we insert all records.

	  if (heap_is_big_length (local_record.length))
	    {
	      scan_cache->cache_last_fix_page = false;
	      // We insert other records normally.
	      error_code = locator_insert_force (thread_p, hfid, class_oid, &dummy_oid, &local_record, has_index,
						 op_type, scan_cache, force_count, pruning_type, pcontext, func_preds,
						 force_in_place, NULL, force_flags);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  return error_code;
		}
	    }
	  else
	    {
	      // get records until we fit the size of a page.
	      if ((DB_ALIGN (local_record.length, HEAP_MAX_ALIGN) + record_overhead + accumulated_records_size)
		  >= heap_max_page_size)
		{
		  VPID new_page_vpid;

		  VPID_SET_NULL (&new_page_vpid);
		  scan_cache->cache_last_fix_page = true;

		  // First alloc a new empty heap page.
		  error_code = heap_alloc_new_page (thread_p, hfid, *class_oid, &home_hint_p, &new_page_vpid);
		  if (error_code != NO_ERROR)
		    {
		      ASSERT_ERROR ();
		      return error_code;
		    }

		  for (size_t j = 0; j < recdes_array.size (); j++)
		    {
		      error_code = locator_insert_force (thread_p, hfid, class_oid, &dummy_oid, &recdes_array[j],
							 has_index, op_type, scan_cache, force_count, pruning_type,
							 pcontext, func_preds, force_in_place, &home_hint_p,
							 force_flags | (use_page_logging ? LC_FORCE_FLAG_BULK_LOGGING
									: LC_FORCE_FLAG_NONE));
		      if (error_code != NO_ERROR)
			{
			  ASSERT_ERROR ();

			  if (home_hint_p.pgptr)
			    {
			      pgbuf_ordered_unfix_and_init (thread_p, home_hint_p.pgptr, &home_hint_p);
			    }

			  if (scan_cache->page_watcher.pgptr)
			    {
			      pgbuf_ordered_unfix_and_init (thread_p, scan_cache->page_watcher.pgptr,
							    &scan_cache->page_watcher);
			    }

			  assert (!pgbuf_is_page_fixed_by_thread (thread_p, &new_page_vpid));

			  return error_code;
			}

		      pgbuf_replace_watcher (thread_p, &scan_cache->page_watcher, &home_hint_p);
		    }

		  if (use_page_logging)
		    {
		      // Now log the whole page. The rows themselves were not logged.
		      pgbuf_log_redo_new_page (thread_p, home_hint_p.pgptr, DB_PAGESIZE, PAGE_HEAP);
		    }

		  // Unfix the page before heap_pages_array.push_back () can throw std::bad_alloc.
		  pgbuf_ordered_unfix_and_init (thread_p, home_hint_p.pgptr, &home_hint_p);
		  assert (!pgbuf_is_page_fixed_by_thread (thread_p, &new_page_vpid));

		  // Add the new VPID to the VPID array.
		  assert (!VPID_ISNULL (&new_page_vpid));
		  heap_pages_array.push_back (new_page_vpid);

		  // Clear the recdes array.
		  recdes_array.clear ();
		  accumulated_records_size = 0;
		}

	      // Add this record to the recdes array and increase the accumulated size.
	      recdes_array.push_back (local_record);
	      accumulated_records_size += DB_ALIGN (local_record.length, HEAP_MAX_ALIGN);
	      accumulated_records_size += record_overhead;	// Add the slot overhead for the record.
	    }
	}

      // We must check if we have records which did not fill an entire page.
      for (size_t i = 0; i < recdes_array.size (); i++)
	{
	  scan_cache->cache_last_fix_page = false;
	  error_code = locator_insert_force (thread_p, hfid, class_oid, &dummy_oid, &recdes_array[i], has_index,
					     op_type, scan_cache, force_count, pruning_type, pcontext, func_preds,
					     force_in_place, NULL, force_flags);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error_code;
	    }
	}

      // Log the postpone operation
      heap_log_postpone_heap_append_pages (thread_p, hfid, class_oid, heap_pages_array);
    }
  catch (const std::bad_alloc &)
    {
      if (home_hint_p.pgptr != NULL)
	{
	  pgbuf_ordered_unfix_and_init (thread_p, home_hint_p.pgptr, &home_hint_p);
	}
      if (scan_cache->page_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix_and_init (thread_p, scan_cache->page_watcher.pgptr, &scan_cache->page_watcher);
	}
      return cubmem::ensure_out_of_memory_error ();
    }

  return error_code;
}

// *INDENT-ON*

void
xsynonym_remove_xasl_by_oid (THREAD_ENTRY * thread_p, OID * oidp)
{
  xcache_remove_by_oid (thread_p, oidp);
}

/*
 * locator_oos_repl_rcvindex () - The replication item of one OOS reference published for the heap record being
 *				   replicated
 */
/* *INDENT-OFF* */
static LOG_RCVINDEX
locator_oos_repl_rcvindex (const cubthread::entry::oos_published_ref & ref, bool is_internal_lob)
{
  if (ref.reused)
    {
      return RVREPL_OOS_REUSE;
    }
  if (OID_ISNULL (&ref.oid))
    {
      return RVREPL_DUMMY_OOS_RECORD;
    }
  return is_internal_lob ? RVREPL_INTERNAL_LOB_INSERT : RVREPL_OOS_INSERT;
}

/*
 * locator_repl_publish_reused_oos () - Record, in its place among the replicated OOS items, an OOS column the
 *				       master's UPDATE reused (CBRD-27230)
 */
static int
locator_repl_publish_reused_oos (THREAD_ENTRY * thread_p, int attrid)
{
  try
    {
      thread_p->oos_oids.push_back ({ oid_Null_oid, NULL_LSA, true });
      thread_p->pair_oos_oids (thread_p->oos_oids.size (), attrid, false);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (thread_p->oos_oids[0]));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return NO_ERROR;
}
/* *INDENT-ON* */

/*
 * locator_copy_reused_oos_stub () - Give a replicated heap record this replica's own stub of an OOS column the
 *				    master's UPDATE reused (CBRD-27230)
 *
 * return: NO_ERROR, or ER_HA_GENERIC_ERROR when the replica's previous version has no stub of the same full length
 *	   for the column
 *   class_oid(in): class of the row
 *   old_recdes(in): the replica's previous version of the row; NULL when the replicated row has none
 *   attrepr(in): the column in the class's current representation
 *   stub(in/out): the column's stub in the replicated record; the master's on entry
 *
 * Note: The stub is looked up by attribute id in old_recdes's own representation. The master's head OID names
 *	 nothing on this replica; the replica's own chain holds the value the master reused. A replica without such a
 *	 stub has diverged, and the apply stops rather than write a stub that names another chain.
 */
static int
locator_copy_reused_oos_stub (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * old_recdes,
			      const OR_ATTRIBUTE * attrepr, char *stub)
{
  OR_CLASSREP *old_rep = NULL;
  int old_rep_cacheindex = -1;
  const OR_ATTRIBUTE *old_attr = NULL;
  char *old_stub = NULL;
  DB_BIGINT master_length = 0;
  DB_BIGINT replica_length = 0;
  const char *divergence = NULL;
  int i;

  if (old_recdes == NULL || old_recdes->data == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "reused OOS column without a previous version while applying replicated heap record");
      return ER_HA_GENERIC_ERROR;
    }

  old_rep = heap_classrepr_get (thread_p, class_oid, NULL, or_rep_id (old_recdes), &old_rep_cacheindex);
  if (old_rep == NULL)
    {
      ASSERT_ERROR ();
      return er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
    }

  for (i = 0; i < old_rep->n_attributes; i++)
    {
      if (old_rep->attributes[i].id == attrepr->id)
	{
	  old_attr = &old_rep->attributes[i];
	  break;
	}
    }

  if (old_attr == NULL || old_attr->is_fixed || !tp_domain_match (old_attr->domain, attrepr->domain, TP_EXACT_MATCH)
      || heap_recdes_get_oos_inline_stub (old_recdes, old_attr->location, &old_stub) != NO_ERROR)
    {
      divergence = "reused OOS column has no OOS stub in the previous version while applying replicated heap record";
    }
  else
    {
      OR_GET_BIGINT (stub + OR_OID_SIZE, &master_length);
      OR_GET_BIGINT (old_stub + OR_OID_SIZE, &replica_length);
      if (master_length != replica_length)
	{
	  divergence =
	    "reused OOS column length differs from the previous version while applying replicated heap record";
	}
      else
	{
	  memcpy (stub, old_stub, OR_OOS_INLINE_SIZE);
	}
    }

  heap_classrepr_free_and_init (old_rep, &old_rep_cacheindex);
  if (divergence != NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, divergence);
      return ER_HA_GENERIC_ERROR;
    }
  return NO_ERROR;
}

/*
 * locator_fixup_oos_oids_in_recdes () - Replace the master's OOS stubs of a replicated heap record with this
 *					  replica's, in attribute order
 *
 *   old_recdes(in): the replica's previous version of an updated row, NULL for an inserted row; the stubs of the
 *		     columns the master reused come from it
 */
static int
locator_fixup_oos_oids_in_recdes (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes,
				  bool require_all_oos_attrs, RECDES * old_recdes)
{
  HEAP_CACHE_ATTRINFO attr_info;
  OR_CLASSREP *classrep = NULL;
  OR_ATTRIBUTE *attrepr = NULL;
  OID oos_oid = oid_Null_oid;
  LOG_LSA oos_identity_stamp = NULL_LSA;
  OR_BUF buf = { NULL, NULL, NULL, NULL };
  char *stub_ptr = NULL;
  int entry = 0;
  int next_entry = 0;
  int oos_oid_count = 0;
  int error = NO_ERROR;
  cubmem::vector < bool > oos_oid_consumed (cubmem::req_heap_id (SHMEM_ID_HEAP_CACHE));
  bool has_typed_oos = false;
  bool has_legacy_oos = false;
  LOG_TDES *repl_tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));

  /* An internal LOB attribute is served by the chain the transaction has been rebuilding, so this record
   * can legitimately arrive in a call that applied no OOS record of its own. */
  if (repl_tdes == NULL || (thread_p->oos_oids.empty () && repl_tdes->oos_repl_lob_chains.empty ())
      || !thread_p->oos_tracking_is_paired ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "missing or inconsistent OOS metadata while applying replicated heap record");
      return ER_HA_GENERIC_ERROR;
    }

  oos_oid_consumed.resize (thread_p->oos_oids.size (), false);

for (int attrid:thread_p->oos_attrids)
    {
      has_typed_oos |= attrid != NULL_ATTRID;
      has_legacy_oos |= attrid == NULL_ATTRID;
    }

  if (has_typed_oos && has_legacy_oos)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "mixed legacy and typed OOS replication metadata");
      return ER_HA_GENERIC_ERROR;
    }

  error = heap_attrinfo_start (thread_p, class_oid, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      return error;
    }

  classrep = attr_info.last_classrepr;

  for (int i = 0; i < classrep->n_attributes; i++)
    {
      attrepr = &classrep->attributes[i];

      if (attrepr->is_fixed != 0)
	{
	  continue;
	}

      /* Read both offset table entries bounding the attribute only after checking that the header and the
       * entries lie inside the record, so a truncated replicated record is rejected instead of read past
       * (CBRD-27874). */
      if (heap_recdes_get_var_offset_pair (recdes, attrepr->location, &entry, &next_entry) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "malformed variable offset table while applying replicated heap record");
	  error = ER_HA_GENERIC_ERROR;
	  goto end;
	}

      if (OR_GET_VAR_OFFSET (entry) == OR_GET_VAR_OFFSET (next_entry) || !OR_IS_OOS (entry))
	{
	  /* a NULL or an inline value */
	  continue;
	}

      int oos_oid_consume_count = 1;
      bool is_internal_lob = (attrepr->type == DB_TYPE_BLOB || attrepr->type == DB_TYPE_CLOB);
      int attr_oos_oid_count = 0;
      bool is_reused = false;

      if (has_legacy_oos)
	{
	  if (oos_oid_count + oos_oid_consume_count > (int) thread_p->oos_oids.size ())
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		      "not enough legacy OOS OIDs while applying replicated heap record");
	      error = ER_HA_GENERIC_ERROR;
	      goto end;
	    }

	  oos_oid = thread_p->oos_oids[oos_oid_count + oos_oid_consume_count - 1].oid;
	  oos_identity_stamp = thread_p->oos_oids[oos_oid_count + oos_oid_consume_count - 1].identity_stamp;
	  is_reused = thread_p->oos_oids[oos_oid_count + oos_oid_consume_count - 1].reused;
	  attr_oos_oid_count = is_reused ? 0 : oos_oid_consume_count;
	  oos_oid_count += oos_oid_consume_count;
	  if (is_reused)
	    {
	      if (heap_recdes_get_oos_inline_stub (recdes, attrepr->location, &stub_ptr) != NO_ERROR)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
			  "malformed OOS inline stub field while applying replicated heap record");
		  error = ER_HA_GENERIC_ERROR;
		  goto end;
		}
	      error = locator_copy_reused_oos_stub (thread_p, class_oid, old_recdes, attrepr, stub_ptr);
	      if (error != NO_ERROR)
		{
		  goto end;
		}
	      continue;
	    }
	}
      else
	{
	  /* Typed entries: account for every OID this call applied for the attribute.  An ordinary OOS
	   * value is one record and therefore one OID; an internal LOB is a chunk chain whose head is
	   * taken from the transaction below, so its count is only bookkeeping here. */
	  for (int oos_index = 0; oos_index < (int) thread_p->oos_oids.size (); oos_index++)
	    {
	      if (oos_oid_consumed[oos_index] || thread_p->oos_attrids[oos_index] != attrepr->id)
		{
		  continue;
		}

	      if (thread_p->oos_oids[oos_index].reused)
		{
		  /* the master's UPDATE reused this column's chain (CBRD-27230) */
		  oos_oid_consumed[oos_index] = true;
		  is_reused = true;
		  oos_oid_count++;
		  continue;
		}

	      if (thread_p->oos_is_internal_lob[oos_index] != is_internal_lob)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
			  "OOS destination type does not match target attribute");
		  error = ER_HA_GENERIC_ERROR;
		  goto end;
		}

	      oos_oid = thread_p->oos_oids[oos_index].oid;
	      oos_identity_stamp = thread_p->oos_oids[oos_index].identity_stamp;
	      oos_oid_consumed[oos_index] = true;
	      attr_oos_oid_count++;
	      oos_oid_count++;
	    }

	  if (is_reused)
	    {
	      /* this replica's own stub from its previous version: the master's head OID names nothing here */
	      if (attr_oos_oid_count != 0)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
			  "OOS attribute both reused and inserted while applying replicated heap record");
		  error = ER_HA_GENERIC_ERROR;
		  goto end;
		}
	      if (heap_recdes_get_oos_inline_stub (recdes, attrepr->location, &stub_ptr) != NO_ERROR)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
			  "malformed OOS inline stub field while applying replicated heap record");
		  error = ER_HA_GENERIC_ERROR;
		  goto end;
		}
	      error = locator_copy_reused_oos_stub (thread_p, class_oid, old_recdes, attrepr, stub_ptr);
	      if (error != NO_ERROR)
		{
		  goto end;
		}
	      continue;
	    }

	  if (is_internal_lob)
	    {
	      /* The chunks may have arrived in earlier calls, so point the record at the chain head tracked on the
	       * transaction, then release the chain so no later record of the transaction can point at this value. */
	      int chain_index = locator_oos_repl_find_lob_chain (repl_tdes, attrepr->id);

	      if (chain_index < 0 && !require_all_oos_attrs)
		{
		  /* An UPDATE of other columns leaves this attribute's value, and its chain, untouched. */
		  continue;
		}
	      if (chain_index < 0 || repl_tdes->oos_repl_lob_chains[chain_index].last_chunk_index != 0)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
			  "no complete LOB chunk chain for the target attribute");
		  error = ER_HA_GENERIC_ERROR;
		  goto end;
		}

	      COPY_OID (&oos_oid, &repl_tdes->oos_repl_lob_chains[chain_index].last_chunk_oid);
	      oos_identity_stamp = repl_tdes->oos_repl_lob_chains[chain_index].last_chunk_identity_stamp;
	      repl_tdes->oos_repl_lob_chains.erase (repl_tdes->oos_repl_lob_chains.begin () + chain_index);
	    }
	  else if (attr_oos_oid_count == 0 && !require_all_oos_attrs)
	    {
	      continue;
	    }
	  else if (attr_oos_oid_count != oos_oid_consume_count)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		      "OOS OID count does not match target attribute");
	      error = ER_HA_GENERIC_ERROR;
	      goto end;
	    }
	}

      /* The or_put_* writers below bound-check only via assert. Locate the stub through the shared field
       * boundary check, so a short or truncated stub field in a malformed replicated record is rejected
       * instead of being written past into the next attribute (CBRD-26950). */
      if (heap_recdes_get_oos_inline_stub (recdes, attrepr->location, &stub_ptr) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "malformed OOS inline stub field while applying replicated heap record");
	  error = ER_HA_GENERIC_ERROR;
	  goto end;
	}

      or_init (&buf, stub_ptr, OR_OOS_INLINE_SIZE);
      or_put_oid (&buf, &oos_oid);

      /* The stub also stores the chain's identity stamp (CBRD-26950). The slave's own insert (for an internal
       * LOB, its head chunk insert) issued it together with the OID, so replace the master's stamp with the
       * local one; the 8-byte length field (kind and length) in between is unchanged. */
      or_advance (&buf, OR_BIGINT_SIZE);
      or_put_bigint (&buf, oos_pack_identity_stamp (oos_identity_stamp));
    }

  if (oos_oid_count != (int) thread_p->oos_oids.size ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "too many OOS OIDs while applying replicated heap record");
      error = ER_HA_GENERIC_ERROR;
    }

end:
  heap_attrinfo_end (thread_p, &attr_info);
  return error;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
int
bridge_locator_fixup_oos_oids_in_recdes (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes,
					 RECDES * old_recdes)
{
  /* Entries a test published without attribute ids are consumed in attribute order (legacy metadata). */
  if (!thread_p->oos_tracking_is_paired ())
    {
      thread_p->oos_attrids.clear ();
      thread_p->oos_is_internal_lob.clear ();
      thread_p->pair_oos_oids (thread_p->oos_oids.size (), NULL_ATTRID, false);
    }
  /* Without a previous version, exercise the INSERT contract: every OOS attribute must be accounted for. */
  return locator_fixup_oos_oids_in_recdes (thread_p, class_oid, recdes, old_recdes == NULL, old_recdes);
}
#endif

/*
 * xlob_create_dir () - create lob dir
 *
 * thread_p (in) : thread_entry.
 * hfid (in) : hfid(in): When creating the LOB directory, use each table's HFID as the directory name to distinguish them
 * attrid_arr (in): An array that stores LOB attribute ids of the table.
                    When creating the LOB directory, each LOB attribute is distinguished by its id
 * attrid_arr_length (in)	 : Length of the attrid_arr array
 */
int
xlob_create_dir (THREAD_ENTRY * thread_p, HFID * hfid, int *attrid_arr, int attrid_arr_length)
{
  char rv_path[PATH_MAX];
  int ret = NO_ERROR;
  LOG_DATA_ADDR addr;
  addr.offset = -1;
  addr.pgptr = NULL;
  addr.vfid = NULL;

  for (int i = 0; i < attrid_arr_length; i++)
    {
      ret = locator_lob_make_dir_path (rv_path, hfid, attrid_arr[i]);
      if (ret != NO_ERROR)
	{
	  return ret;
	}

      log_append_undo_data (thread_p, RVHF_LOB_REMOVE_DIR, &addr, (strlen (rv_path) + 1), &rv_path);

      ret = es_make_dirs (rv_path, NULL);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  return ret;
}

/*
 * xlob_remove_dir () - remove a lob directory
 *
 * thread_p (in) : thread_entry
 * hfid (in) : Used to identify the table when removing the LOB directory
 * attrid (in) : Used to identify the table's LOB attribute when removing the LOB directory.
 *
 * NOTE: A LOB directory is created immediately,
 *       whereas deletion is deferred using the log_append_postpone() function and executed at commit time.
 */
int
xlob_remove_dir (THREAD_ENTRY * thread_p, HFID * hfid, int attrid)
{
  char rv_path[PATH_MAX];
  int ret = NO_ERROR;
  LOG_DATA_ADDR addr;
  addr.offset = -1;
  addr.pgptr = NULL;
  addr.vfid = NULL;

  ret = locator_lob_make_dir_path (rv_path, hfid, attrid);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  log_append_postpone (thread_p, RVHF_LOB_REMOVE_DIR, &addr, (strlen (rv_path) + 1), rv_path);

  return ret;
}

/*
 * locator_lob_make_dir_path () - Construct the directory path for the LOB directory.
 *
 * lob_path (in) : A buffer that stores the LOB path to be constructed and returned.
 * hfid (in) : Used to construct the LOB directory.
 * attrid (in) : Used to construct the LOB directory.
 *               If attrid is -1, it represents all LOB directories for the table.
 *               In this case, the path is a keyword ending in '_' that matches them as a prefix.
 */
static int
locator_lob_make_dir_path (char *lob_path, const HFID * hfid, int attrid)
{
  assert (hfid != NULL);
  assert (lob_path != NULL);

  return es_make_lob_dir_name (lob_path, PATH_MAX, HFID_AS_ARGS (hfid), attrid);
}
