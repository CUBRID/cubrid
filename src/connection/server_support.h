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
 * server_support.h -
 */

#ifndef _SERVER_SUPPORT_H_
#define _SERVER_SUPPORT_H_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error server_support.h belongs to server or stand-alone modules
#endif // not SERVER_MODE and not SA_MODE

#include "connection_defs.h"
#include "connection_sr.h"
#include "thread_entry.hpp"
#include "thread_entry_task.hpp"

#ifndef TIMEOUT_INFINITE
#define TIMEOUT_INFINITE -1
#endif

#ifndef TIMEOUT_NOWAIT
#define TIMEOUT_NOWAIT 0
#endif

enum css_thread_stop_type
{
  THREAD_STOP_WORKERS_EXCEPT_LOGWR,
  THREAD_STOP_LOGWR
};

extern void css_block_all_active_conn (unsigned short stop_phase);

extern unsigned int css_send_error_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *buffer, int buffer_size);
extern unsigned int css_send_data_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *buffer, int buffer_size,
					     int wait_time = 0);
extern unsigned int css_send_reply_and_data_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *reply,
						       int reply_size, char *buffer, int buffer_size,
						       std::function < void () > &&deleter);
extern unsigned int css_send_reply_and_data_to_client_direct (CSS_CONN_ENTRY * conn, unsigned int eid, char *reply,
							      int reply_size, char *buffer, int buffer_size);
#if 0
extern unsigned int css_send_reply_and_large_data_to_client (unsigned int eid, char *reply, int reply_size,
							     char *buffer, INT64 buffer_size);
#endif
extern unsigned int css_send_reply_and_2_data_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *reply,
							 int reply_size, char *buffer1, int buffer1_size, char *buffer2,
							 int buffer2_size, std::function < void () > &&deleter);
extern unsigned int css_send_reply_and_3_data_to_client (CSS_CONN_ENTRY * conn, unsigned int eid, char *reply,
							 int reply_size, char *buffer1, int buffer1_size, char *buffer2,
							 int buffer2_size, char *buffer3, int buffer3_size,
							 std::function < void () > &&deleter);

extern unsigned int css_receive_data_from_client (CSS_CONN_ENTRY * conn, unsigned int eid, char **buffer, int *size);
extern unsigned int css_receive_data_from_client_with_timeout (CSS_CONN_ENTRY * conn, unsigned int eid, char **buffer,
							       int *size, int timeout);
extern unsigned int css_send_abort_to_client (CSS_CONN_ENTRY * conn, unsigned int eid);
extern void
css_initialize_server_interfaces (int (*request_handler)
				  (THREAD_ENTRY * thrd, unsigned int eid, int request, int size, char *buffer));
extern char *css_pack_server_name (const char *server_name, int *name_length);
extern int css_init (THREAD_ENTRY * thread_p, char *server_name, int server_name_length, int connection_id);
extern char *css_add_client_version_string (THREAD_ENTRY * thread_p, const char *version_string);
#if defined (ENABLE_UNUSED_FUNCTION)
extern char *css_get_client_version_string (void);
#endif
extern void css_cleanup_server_queues (unsigned int eid);
extern void css_end_server_request (CSS_CONN_ENTRY * conn);
extern bool css_is_shutdown_timeout_expired (void);
extern struct timeval *css_get_shutdown_timeout (void);

#if defined (SERVER_MODE)
extern bool css_is_shutdowning_server ();
extern void css_start_shutdown_server ();
#endif // SERVER_MODE

extern void css_set_ha_num_of_hosts (int num);
extern int css_get_ha_num_of_hosts (void);
extern HA_SERVER_STATE css_ha_server_state (void);
extern bool css_is_ha_repl_delayed (void);
extern void css_set_ha_repl_delayed (void);
extern void css_unset_ha_repl_delayed (void);
typedef enum
{
  CSS_HA_STATE_CHECK_OTHERS = 0,
  CSS_HA_STATE_CHECK_REGISTER_CLIENT = 1,
  CSS_HA_STATE_CHECK_UNREGISTER_CLIENT = 2
} CSS_HA_STATE_CHECK_WHENCE;

extern int css_check_ha_server_state_for_client (THREAD_ENTRY * thread_p, CSS_HA_STATE_CHECK_WHENCE whence);
extern int css_change_ha_server_state (THREAD_ENTRY * thread_p, HA_SERVER_STATE state, bool force, int timeout,
				       bool heartbeat);
extern int css_notify_ha_log_applier_state (THREAD_ENTRY * thread_p, HA_LOG_APPLIER_STATE state);

/* the HA thread groups of this server: a log receiver and a log applier for every HA peer */
extern void css_ha_group_start (const char *args);
extern void css_ha_group_stop (const char *args);
extern void css_ha_group_stop_all (void);
/* for the thread of a group: its stop request, a sleep the stop ends, and what the stop has to reach */
extern bool css_ha_group_stop_requested (void);
extern bool css_ha_group_sleep (int msecs);
extern void css_ha_group_no_restart (void);
extern void css_ha_group_set_peer_fd (int fd);
/* the transactions of the applier's sessions (its coordinator's, its workers', its apply info thread's) */
extern void css_ha_group_add_tran_index (int tran_index);
extern void css_ha_group_remove_tran_index (int tran_index);
/* a thread the group's thread makes works in the group (NULL: in none) */
extern void *css_ha_group_current (void);
extern void css_ha_group_adopt (void *group);

extern void css_push_external_task (CSS_CONN_ENTRY * conn, cubthread::entry_task * task);
extern void css_push_server_task (CSS_CONN_ENTRY & conn_ref, cubthread::task_submission_options options);
extern void css_get_thread_stats (UINT64 * stats_out);
extern void css_get_thread_runtime_stats (UINT64 * total_slots, UINT64 * target_slots, UINT64 * busy_slots,
					  UINT64 * total_workers, UINT64 * target_workers, UINT64 * busy_workers);
extern size_t css_get_num_request_workers (void);
extern bool css_are_all_request_handlers_suspended (void);
extern int css_get_request_core (const THREAD_ENTRY & thread_ref);
extern void *css_request_slot_enter (THREAD_ENTRY * thread_p);
extern void css_request_slot_leave (THREAD_ENTRY * thread_p, void *slot_pool);
extern bool css_is_log_writer (const THREAD_ENTRY & thread_arg);
extern void css_stop_session_thread (THREAD_ENTRY & stopper_ref, THREAD_ENTRY & thread_ref,
				     css_thread_stop_type stop_phase);
extern int css_get_queued_transaction_request_core (int (*get_holder_waits) (int tran_index));
extern size_t css_count_transaction_worker_threads (THREAD_ENTRY * thread_p, int tran_index, int client_id);
extern void css_set_max_concurrency_and_workers (std::size_t max_concurrency, std::size_t max_worker);

extern void css_set_thread_info (THREAD_ENTRY * thread_p, int client_id, int rid, int tran_index,
				 int net_request_index);
extern int css_get_client_id (THREAD_ENTRY * thread_p);
extern unsigned int css_get_comm_request_id (THREAD_ENTRY * thread_p);
extern struct css_conn_entry *css_get_current_conn_entry (void);
extern int css_check_conn (CSS_CONN_ENTRY * p);

extern int css_check_accessibility (SOCKET new_fd);
extern bool css_is_ha_node_address (SOCKET fd);

extern size_t css_get_max_connections ();

#if defined (SERVER_MODE)
extern int css_job_queues_start_scan (THREAD_ENTRY * thread_p, int show_type, DB_VALUE ** arg_values, int arg_cnt,
				      void **ptr);
#else // not SERVER_MODE = SA_MODE
// SA_MODE does not have access to server_support.c, but job scan is a common function
// however, on SA_MODE, the result is always empty list
inline int
css_job_queues_start_scan (THREAD_ENTRY * thread_p, int show_type, DB_VALUE ** arg_values, int arg_cnt, void **ptr)
{
  // suppress all unused parameter warnings
  (void) thread_p;
  (void) show_type;
  (void) arg_values;
  (void) arg_cnt;

  *ptr = NULL;
  return NO_ERROR;
}
#endif // not SERVER_MODE = SA_MODE

#endif /* _SERVER_SUPPORT_H_ */
