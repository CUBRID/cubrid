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
 * log_manager.h - LOG AND RECOVERY MANAGER (AT THE SERVER)
 *
 */

#ifndef _LOG_MANAGER_H_
#define _LOG_MANAGER_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "config.h"
#include "disk_manager.h"
#include "error_manager.h"
#include "file_io.h"
#include "log_comm.h"
#include "log_impl.h"
#include "log_lsa.hpp"
#include "recovery.h"
#include "storage_common.h"
#include "thread_compat.hpp"

#include <time.h>
#include <deque>
#include <utility>
#include <vector>

// forward declarations
struct bo_restart_arg;

#define LOG_TOPOP_STACK_INIT_SIZE 1024

typedef struct log_topop_range LOG_TOPOP_RANGE;
struct log_topop_range
{
  LOG_LSA start_lsa;
  LOG_LSA end_lsa;
};

#define LOG_IS_SYSTEM_OP_STARTED(tdes) ((tdes)->topops.last >= 0)

extern const char *log_to_string (LOG_RECTYPE type);
extern bool log_is_in_crash_recovery (void);
extern bool log_is_in_crash_recovery_and_not_yet_completes_redo (void);
extern LOG_LSA *log_get_restart_lsa (void);
extern LOG_LSA *log_get_crash_point_lsa (void);
extern LOG_LSA log_get_append_lsa (void);
extern void log_get_prior_lsa (LOG_LSA * lsa_out);
extern bool logpb_no_logging_index_build_begin (void);
extern void logpb_no_logging_index_build_end (void);
extern LOG_LSA log_get_eof_lsa (void);
extern bool log_is_logged_since_restart (const LOG_LSA * lsa_ptr);
extern int log_get_db_start_parameters (INT64 * db_creation, LOG_LSA * chkpt_lsa);
extern int log_get_num_pages_for_creation (int db_npages);
extern int log_create (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
		       const char *prefix_logname, DKNPAGES npages);
extern void log_initialize (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
			    const char *prefix_logname, int ismedia_crash, bo_restart_arg * r_args);
extern void log_run_deferred_restart_checkpoint (THREAD_ENTRY * thread_p);
#if defined(ENABLE_UNUSED_FUNCTION)
extern int log_update_compatibility_and_release (THREAD_ENTRY * thread_p, float compatibility, char release[]);
#endif
extern void log_abort_all_active_transaction (THREAD_ENTRY * thread_p);
extern void log_final (THREAD_ENTRY * thread_p);
extern void log_stop_ha_delay_registration ();
extern void log_stop_checkpoint_daemon ();
extern void log_restart_emergency (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
				   const char *prefix_logname);
extern void log_append_undoredo_data (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				      int undo_length, int redo_length, const void *undo_data, const void *redo_data);
extern void log_append_undoredo_data2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid,
				       PAGE_PTR pgptr, PGLENGTH offset, int undo_length, int redo_length,
				       const void *undo_data, const void *redo_data);
extern void log_append_undo_data (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr, int length,
				  const void *data);
extern void log_append_undo_data2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid, PAGE_PTR pgptr,
				   PGLENGTH offset, int length, const void *data);
extern void log_append_redo_data (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr, int length,
				  const void *data);
extern void log_append_redo_data2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid, PAGE_PTR pgptr,
				   PGLENGTH offset, int length, const void *data);
extern void log_append_undoredo_crumbs (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
					int num_undo_crumbs, int num_redo_crumbs, const LOG_CRUMB * undo_crumbs,
					const LOG_CRUMB * redo_crumbs);
extern int log_append_mvcc_undo_data_with_mvccid (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex,
						  LOG_DATA_ADDR * addr, int length, const void *data, MVCCID mvccid);
extern void log_append_undo_crumbs (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				    int num_crumbs, const LOG_CRUMB * crumbs);
extern void log_append_redo_crumbs (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				    int num_crumbs, const LOG_CRUMB * crumbs);

extern void log_append_undoredo_recdes (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
					const RECDES * undo_recdes, const RECDES * redo_recdes);
extern void log_append_undoredo_recdes2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid,
					 PAGE_PTR pgptr, PGLENGTH offset, const RECDES * undo_recdes,
					 const RECDES * redo_recdes);

extern void log_append_undo_recdes (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				    const RECDES * recdes);
extern void log_append_undo_recdes2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid, PAGE_PTR pgptr,
				     PGLENGTH offset, const RECDES * recdes);

extern void log_append_redo_recdes (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				    const RECDES * recdes);
extern void log_append_redo_recdes2 (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid, PAGE_PTR pgptr,
				     PGLENGTH offset, const RECDES * recdes);

extern void log_append_dboutside_redo (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, int length, const void *data);
extern int log_append_postpone (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr, int length,
				const void *data);
extern void log_append_compensate (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VPID * vpid, PGLENGTH offset,
				   PAGE_PTR pgptr, int length, const void *data, LOG_TDES * tdes);
extern void log_append_compensate_with_undo_nxlsa (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VPID * vpid,
						   PGLENGTH offset, PAGE_PTR pgptr, int length, const void *data,
						   LOG_TDES * tdes, const LOG_LSA * undo_nxlsa);
extern void log_append_ha_server_state (THREAD_ENTRY * thread_p, int state);
extern void log_append_empty_record (THREAD_ENTRY * thread_p, LOG_RECTYPE logrec_type, LOG_DATA_ADDR * addr);
extern void log_skip_logging_set_lsa (THREAD_ENTRY * thread_p, LOG_DATA_ADDR * addr);
extern void log_skip_logging (THREAD_ENTRY * thread_p, LOG_DATA_ADDR * addr);
extern LOG_LSA *log_append_savepoint (THREAD_ENTRY * thread_p, const char *savept_name);
extern bool log_check_system_op_is_started (THREAD_ENTRY * thread_p);
extern int log_get_system_op_level (THREAD_ENTRY * thread_p);
extern LOG_LSA *log_get_parent_lsa_system_op (THREAD_ENTRY * thread_p, LOG_LSA * parent_lsa);
extern bool log_is_tran_in_system_op (THREAD_ENTRY * thread_p);
extern int log_add_to_modified_class_list (THREAD_ENTRY * thread_p, const char *classname, const OID * class_oid);
extern bool log_is_class_being_modified (THREAD_ENTRY * thread_p, const OID * class_oid);
extern TRAN_STATE log_commit_local (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool retain_lock, bool is_local_tran);
extern TRAN_STATE log_abort_local (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool is_local_tran);
extern TRAN_STATE log_commit (THREAD_ENTRY * thread_p, int tran_index, bool retain_lock);
extern TRAN_STATE log_abort (THREAD_ENTRY * thread_p, int tran_index);
extern TRAN_STATE log_abort_partial (THREAD_ENTRY * thread_p, const char *savepoint_name, LOG_LSA * savept_lsa);
extern TRAN_STATE log_complete (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_RECTYPE iscommitted,
				LOG_GETNEWTRID get_newtrid, LOG_WRITE_EOT_LOG wrote_eot_log);
extern TRAN_STATE log_complete_for_2pc (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_RECTYPE iscommitted,
					LOG_GETNEWTRID get_newtrid);
extern void log_do_postpone (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * start_posplsa);
extern int log_execute_run_postpone (THREAD_ENTRY * thread_p, LOG_LSA * log_lsa, LOG_REC_REDO * redo,
				     char *redo_rcv_data);
extern int log_recreate (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
			 const char *prefix_logname, DKNPAGES log_npages, FILE * outfp);
extern bool log_is_active_log_sane (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
				    const char *prefix_logname);
extern PGLENGTH log_get_io_page_size (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
				      const char *prefix_logname);
extern int log_get_charset_from_header_page (THREAD_ENTRY * thread_p, const char *db_fullname, const char *logpath,
					     const char *prefix_logname);
extern int log_rv_copy_char (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void log_rv_dump_char (FILE * fp, int length, void *data);
extern void log_rv_dump_hexa (FILE * fp, int length, void *data);
extern int log_rv_outside_noop_redo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int log_rv_no_logging_index_durable_redo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int log_rv_no_logging_index_committed_redo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int log_rv_undoredo_sysmeta_version (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
#if defined(ENABLE_UNUSED_FUNCTION)
extern void log_simulate_crash (THREAD_ENTRY * thread_p, int flush_log, int flush_data_pages);
#endif
extern void log_append_run_postpone (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, LOG_DATA_ADDR * addr,
				     const VPID * rcv_vpid, int length, const void *data, const LOG_LSA * ref_lsa);
extern int log_get_next_nested_top (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_LSA * start_postpone_lsa,
				    LOG_TOPOP_RANGE ** out_nxtop_range_stack);
extern void log_append_sysop_end (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_REC_SYSOP_END * sysop_end,
				  int data_size, const char *data);
extern void log_append_repl_sysop_end (THREAD_ENTRY * thread_p, LOG_TDES * tdes, LOG_REC_SYSOP_END * sysop_end,
				       int data_size, const char *data, bool by_keys, size_t key_begin,
				       LOG_LSA * sysop_end_lsa_out);
extern void log_append_repl_info (THREAD_ENTRY * thread_p, LOG_TDES * tdes, bool is_commit);

extern void log_append_supplemental_info (THREAD_ENTRY * thread_p, SUPPLEMENT_REC_TYPE rec_type, int length,
					  const void *data);
extern int log_append_supplemental_lsa (THREAD_ENTRY * thread_p, SUPPLEMENT_REC_TYPE rec_type, OID * classoid,
					LOG_LSA * undo_lsa, LOG_LSA * redo_lsa);

extern int log_append_supplemental_undo_record (THREAD_ENTRY * thread_p, RECDES * undo_recdes, TDE_ALGORITHM tde_algo);
extern void log_append_supplemental_oos_copy (THREAD_ENTRY * thread_p, int length, const void *data,
					      TDE_ALGORITHM tde_algo);

extern void log_note_supplemental_serial_created (THREAD_ENTRY * thread_p, const OID * serial_oid);
extern int log_append_supplemental_serial (THREAD_ENTRY * thread_p, const char *serial_name, int cached_num,
					   OID * classoid, const OID * serial_oid);
/*
 * FOR DEBUGGING
 */
extern void xlog_dump (THREAD_ENTRY * thread_p, FILE * out_fp, int isforward, LOG_PAGEID start_logpageid,
		       DKNPAGES dump_npages, TRANID desired_tranid);

extern int log_active_log_header_start_scan (THREAD_ENTRY * thread_p, int show_type, DB_VALUE ** arg_values,
					     int arg_cnt, void **ptr);
extern SCAN_CODE log_active_log_header_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values,
						  int out_cnt, void *ptr);
extern int log_active_log_header_end_scan (THREAD_ENTRY * thread_p, void **ptr);

extern int log_archive_log_header_start_scan (THREAD_ENTRY * thread_p, int show_type, DB_VALUE ** arg_values,
					      int arg_cnt, void **ptr);
extern SCAN_CODE log_archive_log_header_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values,
						   int out_cnt, void *ptr);
extern int log_archive_log_header_end_scan (THREAD_ENTRY * thread_p, void **ptr);
extern SCAN_CODE log_get_undo_record (THREAD_ENTRY * thread_p, LOG_PAGE * log_page_p, LOG_LSA process_lsa,
				      RECDES * recdes);
/* read an undo image out of the in-flight window instead of draining to a log page first */
extern bool log_get_undo_record_from_inflight (THREAD_ENTRY * thread_p, const LOG_LSA * lsa, RECDES * recdes,
					       SCAN_CODE * scan_out);
/* read an undo image in place out of the log page buffer instead of copying its page first */
extern bool log_get_undo_record_from_buffer (THREAD_ENTRY * thread_p, const LOG_LSA * lsa, const LOG_LSA * copied_lsa,
					     RECDES * recdes, SCAN_CODE * scan_out);

extern void log_sysop_start (THREAD_ENTRY * thread_p);
extern void log_sysop_start_atomic (THREAD_ENTRY * thread_p);
extern void log_sysop_abort (THREAD_ENTRY * thread_p);
extern void log_sysop_abort_and_defer_wake (THREAD_ENTRY * thread_p, const LOG_LSA * start_lsa);
extern void log_sysop_attach_to_outer (THREAD_ENTRY * thread_p);
extern void log_sysop_commit (THREAD_ENTRY * thread_p);
/* Releases the page latches the caller held to keep its system operation undoable. A crash before
 * LOG_SYSOP_START_POSTPONE is durable still undoes the operation, so release only what WAL orders after it: no locks.
 * It must not log. */
typedef void (*LOG_SYSOP_RELEASE_FUNC) (THREAD_ENTRY * thread_p, void *arg);
extern void log_sysop_commit_and_release (THREAD_ENTRY * thread_p, LOG_SYSOP_RELEASE_FUNC release_func,
					  void *release_arg);
extern void log_sysop_end_logical_undo (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VFID * vfid,
					int undo_size, const char *undo_data);
extern void log_sysop_end_logical_compensate (THREAD_ENTRY * thread_p, LOG_LSA * undo_nxlsa);
extern void log_sysop_end_logical_run_postpone (THREAD_ENTRY * thread_p, LOG_LSA * posp_lsa);
extern void log_sysop_end_recovery_postpone (THREAD_ENTRY * thread_p, LOG_REC_SYSOP_END * log_record, int data_size,
					     const char *data);
extern int log_read_sysop_start_postpone (THREAD_ENTRY * thread_p, LOG_LSA * log_lsa, LOG_PAGE * log_page,
					  bool with_undo_data, LOG_REC_SYSOP_START_POSTPONE * sysop_start_postpone,
					  int *undo_buffer_size, char **undo_buffer, int *undo_size, char **undo_data);

extern const char *log_sysop_end_type_string (LOG_SYSOP_END_TYPE end_type);

extern INT64 log_get_clock_msec (void);

extern void log_wakeup_remove_log_archive_daemon ();
extern void log_wakeup_checkpoint_daemon ();
extern void log_wakeup_log_flush_daemon ();
extern void log_wakeup_log_flush_daemon_for_full_prior_list (THREAD_ENTRY * thread_p, const LOG_LSA * lsa);

extern bool log_is_log_flush_daemon_available ();
#if defined (SERVER_MODE)
extern void log_flush_daemon_get_stats (UINT64 * statsp);
#endif // SERVER_MODE

extern void log_update_global_btid_online_index_stats (THREAD_ENTRY * thread_p);

#if defined (SERVER_MODE)
extern void cdc_daemons_init ();
extern void cdc_daemons_destroy ();
#endif

extern LOG_PAGEID cdc_min_log_pageid_to_keep ();
extern int cdc_find_lsa_in_progress ();

/*
 * Log-extraction sessions, common to CDC and flashback.
 *
 * Each of them keeps one server-wide session that only the connection which
 * opened it may use or end, and both read the log on behalf of a DBA. The
 * functions below are the single place that decides who may do so; CDC and
 * flashback differ only in the arguments they pass (who counts as a DBA, and
 * whether a new connection may take over a live session).
 *
 * The owner is remembered by fd and client id, not by CSS_CONN_ENTRY: an entry
 * is reused once its connection closes, so a pointer alone cannot tell a later,
 * unrelated connection from the one that opened the session.
 */
typedef struct log_extract_owner
{
  pthread_mutex_t lock;
  SOCKET fd;			/* the owner's socket, INVALID_SOCKET if there is no session */
  int client_id;		/* the owner's client id, -1 if there is no session */
  bool busy;			/* one of the owner's requests is being served */
} LOG_EXTRACT_OWNER;

#define LOG_EXTRACT_OWNER_INITIALIZER { PTHREAD_MUTEX_INITIALIZER, INVALID_SOCKET, -1, false }

typedef enum
{
  LOG_EXTRACT_CDC,		/* a CDC log-server channel, authenticated by its own handshake */
  LOG_EXTRACT_FLASHBACK		/* a booted client connection running flashback */
} LOG_EXTRACT_KIND;

typedef enum
{
  LOG_EXTRACT_LSA_ISSUED,	/* the position the server handed out last */
  LOG_EXTRACT_LSA_PREVIOUS,	/* the position before that, asked again after a lost reply */
  LOG_EXTRACT_LSA_IN_RANGE,	/* not handed out, but inside the range the session was opened for */
  LOG_EXTRACT_LSA_REJECTED
} LOG_EXTRACT_LSA_MATCH;

extern bool log_extract_check_authorization (THREAD_ENTRY * thread_p, LOG_EXTRACT_KIND kind);
extern bool log_extract_owner_claim (LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p, bool takeover,
				     SOCKET * prev_fd, int *prev_client_id);
extern bool log_extract_owner_is_owner (LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p);
extern bool log_extract_owner_is_active (LOG_EXTRACT_OWNER * owner);
extern bool log_extract_owner_begin_request (LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p);
extern void log_extract_owner_end_request (LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p);
extern bool log_extract_owner_release (LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p);
extern void log_extract_owner_lock (LOG_EXTRACT_OWNER * owner);
extern void log_extract_owner_unlock (LOG_EXTRACT_OWNER * owner);
extern bool log_extract_owner_is_owner_locked (const LOG_EXTRACT_OWNER * owner, THREAD_ENTRY * thread_p);
extern void log_extract_owner_clear_locked (LOG_EXTRACT_OWNER * owner);
extern LOG_EXTRACT_LSA_MATCH log_extract_match_lsa (const LOG_LSA * lsa, const LOG_LSA * issued,
						    const LOG_LSA * previous, const LOG_LSA * range_start,
						    const LOG_LSA * range_end);

/* The connection that opened the CDC session. Only a connection that passed the
 * CDC challenge can claim it (scdc_start_session), so every other CDC request only
 * has to check that its caller is this owner, with no new wire field. */
extern LOG_EXTRACT_OWNER cdc_Session_owner;

/* cdc functions */
extern int cdc_find_lsa (THREAD_ENTRY * thread_p, time_t * input_time, LOG_LSA * start_lsa);
extern int cdc_find_user_info (THREAD_ENTRY * thread_p, const char *user_name, char *password, int password_size,
			       bool * is_dba_group, bool * is_loginable);
extern bool cdc_get_user_info (THREAD_ENTRY * thread_p, const char *user_name, char *password, int password_size,
			       bool * is_dba_group);
extern int cdc_set_configuration (int max_log_item, int timeout, int all_in_cond, char **user, int num_user,
				  uint64_t * classoids, int num_class, int session_flags);
extern int cdc_get_logitem_info (THREAD_ENTRY * thread_p, LOG_LSA * start_lsa, int *total_length, int *num_log_info);
extern int cdc_initialize ();
extern int cdc_finalize ();
extern int cdc_free_extraction_filter ();
extern int cdc_cleanup (THREAD_ENTRY * thread_p);
extern void cdc_update_arv_num_to_keep (THREAD_ENTRY * thread_p, const LOG_LSA * bundle_start_lsa);
extern void cdc_cleanup_consumer ();
extern int cdc_make_loginfo (THREAD_ENTRY * thread_p, LOG_LSA * start_lsa);
extern int cdc_get_loginfo_metadata (LOG_LSA * lsa, int *length, int *num_log_info);

extern int cdc_validate_lsa (THREAD_ENTRY * thread_p, LOG_LSA * lsa);
extern int cdc_set_extraction_lsa (LOG_LSA * lsa, bool resumes);
extern void cdc_reinitialize_queue (LOG_LSA * start_lsa);

extern void cdc_pause_producer ();
extern void cdc_wakeup_producer ();
extern void cdc_kill_producer ();

extern void cdc_pause_consumer ();
extern void cdc_wakeup_consumer ();

// *INDENT-OFF*
/*
 * cdc_rollback_ranges - the log ranges of one transaction that its partial rollbacks undid
 *
 * A LOG_SUPPLEMENT_ROLLBACK_TO record at END LSA that carries START LSA undid every record of the transaction between
 * them, (START LSA, END LSA), except the committed system operations it skipped (the kept ranges). Partial rollbacks
 * end in reverse order of their starts, so two ranges are either disjoint or one holds the other. Ranges can be added
 * in any order; flashback adds them while walking the log backward.
 *
 * Only the item records (the DML and DDL supplemental records) are judged by is_undone. LOG_SUPPLEMENT_TRAN_USER is
 * logged once before the first item of the transaction and names the user of the later items too, so it stays.
 */
/*
 * nested_lsa_ranges - log ranges that are disjoint or nested, to find the innermost one that holds an lsa
 *
 * They are sorted by start, and a range comes before the ones it holds (a longer one first at the same start), so the
 * range that holds another comes before it. innermost_holding looks at the last range that starts before the lsa and,
 * when it does not hold the lsa, goes to the range that holds it: a range before it that holds the lsa holds it too.
 */
class nested_lsa_ranges
{
  public:
    void insert (const LOG_LSA &start_lsa, const LOG_LSA &end_lsa);
    /* index of the innermost range that holds lsa (start < lsa < end), or -1 */
    int innermost_holding (const LOG_LSA &lsa) const;
    const log_lsa_range &operator[] (int i) const
    {
      return m_ranges[i];
    }
    void clear ()
    {
      m_ranges.clear ();
      m_parents.clear ();
      m_open.clear ();
      m_parents_valid = true;
    }

  private:
    void link_parents () const;

    std::deque<log_lsa_range> m_ranges;	/* flashback adds them backward, mostly at the front */
    /* index of the range that holds each one, or -1; made when first needed after an insert */
    mutable std::vector<int> m_parents;
    mutable std::vector<int> m_open;	/* link_parents' stack of the ranges that may hold the next one */
    mutable bool m_parents_valid = true;
};

class cdc_rollback_ranges
{
  public:
    int add_rollback_to (const LOG_LSA &start_lsa, const LOG_LSA &end_lsa,
			 const std::vector<log_lsa_range> &kept);
    bool is_undone (const LOG_LSA &lsa) const;
    void clear ()
    {
      m_ranges.clear ();
      m_kept.clear ();
    }

  private:
    nested_lsa_ranges m_ranges;	/* (start, end) of the partial rollbacks */
    /* committed system operations the partial rollbacks skipped (system operations nest too) */
    nested_lsa_ranges m_kept;
};
// *INDENT-ON*

extern SCAN_CODE cdc_get_undo_record (THREAD_ENTRY * thread_p, LOG_PAGE * log_page_p, LOG_LSA lsa,
				      RECDES * undo_recdes);
extern int cdc_parse_rollback_to (const char *data, int length, const LOG_LSA * lsa, LOG_LSA * start_lsa,
				  std::vector < std::pair < LOG_LSA, LOG_LSA >> *kept);
extern int cdc_get_rollback_to (THREAD_ENTRY * thread_p, LOG_PAGE * log_page_p, LOG_LSA lsa, LOG_LSA * start_lsa,
				std::vector < std::pair < LOG_LSA, LOG_LSA >> *kept);

extern int cdc_get_recdes (THREAD_ENTRY * thread_p, LOG_LSA * undo_lsa, RECDES * undo_recdes, LOG_LSA * redo_lsa,
			   RECDES * redo_recdes, bool is_flashback);
extern int cdc_make_dml_loginfo (THREAD_ENTRY * thread_p, int trid, char *user, CDC_DML_TYPE dml_type, OID classoid,
				 RECDES * undo_recdes, RECDES * redo_recdes, CDC_LOGINFO_ENTRY * dml_entry,
				 bool is_flashback, const LOG_LSA * dml_lsa);

//
// log critical section
//

void LOG_CS_ENTER (THREAD_ENTRY * thread_p);
void LOG_CS_ENTER_READ_MODE (THREAD_ENTRY * thread_p);
void LOG_CS_EXIT (THREAD_ENTRY * thread_p);
void LOG_CS_DEMOTE (THREAD_ENTRY * thread_p);
void LOG_CS_PROMOTE (THREAD_ENTRY * thread_p);

bool LOG_CS_OWN (THREAD_ENTRY * thread_p);
bool LOG_CS_OWN_WRITE_MODE (THREAD_ENTRY * thread_p);

#endif /* _LOG_MANAGER_H_ */
