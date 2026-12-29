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

// The code a CAS process, a utility process or an HA daemon process ran alone runs in the server's threads: a
// session, a tool's session, an applier each run it at once. A variable that code keeps for its process (a file or
// function static, not thread_local) is shared by all of them (#712). This test reads the server library's objects
// of that code and lists every writable data object that is not thread_local: each must be in the table below, with
// the reason it is safe to share. A new one is either made the thread's or the run's (CAS_TLS, la_Run, thread_local)
// or added with its reason.

#include "gtest/gtest.h"

#include <cxxabi.h>

#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;


namespace
{
  // the sources the server library compiles that develop compiles only into a client or a utility process, and
  // the HA daemons' code (log_applier, log_writer)
  const char *const SOURCES[] =
  {
    "adoption.cpp",
    "authenticate.c",
    "authenticate_access_auth.cpp",
    "authenticate_access_class.cpp",
    "authenticate_access_user.cpp",
    "authenticate_cache.cpp",
    "authenticate_context.cpp",
    "authenticate_grant.cpp",
    "authenticate_migration.cpp",
    "authenticate_owner.cpp",
    "authenticate_password.cpp",
    "boot_cl.c",
    "broker_acl.c",
    "broker_filename.c",
    "broker_util.c",
    "cas_common_execute.c",
    "cas_common_function.c",
    "cas_common_vars.c",
    "cas_conn_helpers.c",
    "cas_csql.cpp",
    "cas_dispatch.c",
    "cas_error.c",
    "cas_execute.c",
    "cas_function.c",
    "cas_handle.c",
    "cas_log.c",
    "cas_meta.c",
    "cas_net_buf.c",
    "cas_network.c",
    "cas_optimization.c",
    "cas_schema_info.c",
    "cas_server_support.cpp",
    "cas_sql_log2.c",
    "cas_ssl.c",
    "cas_str_like.c",
    "cas_util.c",
    "cas_xa.c",
    "checksumdb.c",
    "class_description.cpp",
    "class_object.c",
    "client_session_context.cpp",
    "cnf.c",
    "compactdb_cl.c",
    "compactdb_common.c",
    "compile.c",
    "csql.c",
    "csql_result.c",
    "csql_result_format.c",
    "csql_session.c",
    "csql_support.c",
    "cursor.c",
    "db_admin.c",
    "db_class.c",
    "db_info.c",
    "db_method_static.cpp",
    "db_obj.c",
    "db_old.c",
    "db_query.c",
    "db_stmt_cache.cpp",
    "db_temp.c",
    "db_vdb.c",
    "db_virt.c",
    "dbtype_function.c",
    "ddl_log.c",
    "double_byte_support.c",
    "driver_session.cpp",
    "dynamic_load.c",
    "execute_schema.c",
    "execute_statement.c",
    "extract_schema.cpp",
    "file_hash.c",
    "flashback_cl.c",
    "func_type.cpp",
    "hide_password.cpp",
    "histogram_cl.cpp",
    "jsp_cl.cpp",
    "keyword.c",
    "load_db.c",
    "load_object.c",
    "locator_cl.c",
    "log_applier.c",
    "log_applier_coordinator.cpp",
    "log_applier_gate.cpp",
    "log_applier_inflight.cpp",
    "log_applier_pending.cpp",
    "log_applier_result_queue.cpp",
    "log_applier_sql_log.c",
    "log_applier_stat.cpp",
    "log_applier_stat_print.cpp",
    "log_applier_stat_store.cpp",
    "log_applier_task_queue.cpp",
    "log_applier_worker.cpp",
    "log_applier_worker_context.cpp",
    "log_applier_wset_label.cpp",
    "log_writer.c",
    "memory_monitor_cl.cpp",
    "method_callback.cpp",
    "method_oid_handler.cpp",
    "method_query_handler.cpp",
    "method_transform.c",
    "name_resolution.c",
    "network_callback_cl.cpp",
    "network_histogram.cpp",
    "network_interface_cl.c",
    "object_accessor.c",
    "object_description.cpp",
    "object_print.c",
    "object_print_util.cpp",
    "object_printer.cpp",
    "object_template.c",
    "parse_dbi.c",
    "parse_evaluate.c",
    "parse_tree.c",
    "parse_tree_cl.c",
    "parse_type.cpp",
    "parser_allocator.cpp",
    "parser_support.c",
    "plan_generation.c",
    "px_query_checker.cpp",
    "px_scan_checker.cpp",
    "query_bitset.c",
    "query_cl.c",
    "query_graph.c",
    "query_planner.c",
    "query_replace.c",
    "query_result.c",
    "query_rewrite.c",
    "query_rewrite_auto_parameterize.c",
    "query_rewrite_select.c",
    "query_rewrite_set.c",
    "query_rewrite_subquery.c",
    "query_rewrite_term.c",
    "quick_fit.c",
    "row_snapshot_cl.cpp",
    "scanner_support.c",
    "schema_class_truncator.cpp",
    "schema_information_schema_install.cpp",
    "schema_information_schema_install_query_spec.cpp",
    "schema_manager.c",
    "schema_system_catalog_install.cpp",
    "schema_system_catalog_install_query_spec.cpp",
    "schema_system_metadata_builder.cpp",
    "schema_system_metadata_definition.cpp",
    "schema_template.c",
    "semantic_check.c",
    "sensitivity_label.cpp",
    "show_meta.c",
    "sp_catalog.cpp",
    "sp_context_rules.cpp",
    "statistics_cl.c",
    "stream_client.c",
    "transaction_cl.c",
    "transform_cl.c",
    "trigger_description.cpp",
    "trigger_manager.c",
    "type_checking.c",
    "unload_object.c",
    "unload_object_file.c",
    "unload_schema.c",
    "unloaddb.c",
    "util_cs.c",
    "view_transform.c",
    "virtual_object.c",
    "work_space.c",
    "xasl_generation.c",
    "xasl_regu_alloc.cpp",
    "xasl_to_stream.c"
  };

  // object -> why sharing it between the server's threads is safe
  const std::map<std::string, std::string> SHARED =
  {
    {
      "adoption.cpp cubconn::adoption::adoption_Manager",
      "made at server start, gone at server stop"
    },
    {
      "authenticate_access_auth.cpp AU_TYPE_SET",
      "no write after its static initialization"
    },
    {
      "authenticate_password.cpp au_password_sequences",
      "no write after its static initialization"
    },
    {
      "boot_cl.c boot_Client_id_buffer",
      "set once at server boot (boot_initialize_client_modules)"
    },
    {
      "boot_cl.c boot_Ip_address",
      "set once at server boot (boot_initialize_client_modules)"
    },
    {
      "boot_cl.c boot_Is_client_all_final",
      "set at shutdown or exit"
    },
    {
      "boot_cl.c boot_Process_id",
      "set at shutdown or exit"
    },
    {
      "boot_cl.c boot_Shared_client_context",
      "set once at server boot (boot_initialize_client_modules)"
    },
    {
      "boot_cl.c boot_User_volid",
      "set once at server boot (boot_initialize_client_modules)"
    },
    {
      "broker_filename.c cubrid_Dir",
      "filled once at server boot (cas_server_speaker_boot_init), read after"
    },
    {
      "broker_filename.c cubrid_file",
      "filled once at server boot (cas_server_speaker_boot_init), read after"
    },
    {
      "broker_util.c db_err_log_file",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "cas_common_function.c crash_bind_fd",
      "written by the one crash handler that holds cas_server_crash_sql_dump's flag"
    },
    {
      "cas_common_function.c crash_bind_line",
      "written by the one crash handler that holds cas_server_crash_sql_dump's flag"
    },
    {
      "cas_common_vars.c cas_shard_flag",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c program_name",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c psize_at_start",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c shm_appl",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c shm_proxy_id",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c shm_shard_cas_id",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_common_vars.c shm_shard_id",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "broker_acl.c access_info",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "broker_acl.c access_info_changed",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "broker_acl.c num_access_info",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "cas_error.c server_aborted",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "cas_server_support.cpp cas_Access_log_mutex",
      "under cas_Access_log_mutex"
    },
    {
      "cas_server_support.cpp cas_Block_armed",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Block_build",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Block_build_size",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Block_fd",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Block_path",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Block_table",
      "set once at server boot (cas_server_speaker_boot_init), before the first session, read after"
    },
    {
      "cas_server_support.cpp cas_Crash_slots",
      "atomic list, nodes never freed"
    },
    {
      "cas_server_support.cpp cas_Shm_stub",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_server_support.cpp cas_server_crash_sql_dump(int)::copy",
      "written by the one crash handler that holds cas_server_crash_sql_dump's flag"
    },
    {
      "cas_server_support.cpp cas_server_crash_sql_dump(int)::dumping",
      "one crash handler writes at a time (atomic_flag)"
    },
    {
      "cas_server_support.cpp cas_shutdown_signo",
      "set once at server boot (cas_server_speaker_boot_init) or by a signal, read after"
    },
    {
      "cas_sql_log2.c log_count",
      "atomic counter, read and incremented in one step"
    },
    {
      "cas_util.c ut_uchar2ipstr(unsigned char*)::ip_str",
      "written by CAS process code (cas.c, broker monitor) the server does not run, or never read in the server"
    },
    {
      "class_object.c Template_area",
      "an AREA made once at server boot; area_alloc is lock-free in the server"
    },
    {
      "client_session_context.cpp csc_db_connect_status()::server_connect_status",
      "server_connect_status is the server's own, outside any session"
    },
    {
      "csql.c csql_Database_connected",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Editor_cmd",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Exit_env",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Formatter_cmd",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Is_histo_on",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Jmp_buf",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Pager_cmd",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Print_cmd",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Prompt",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Prompt_format",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Prompt_offline",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Prompt_user_defined",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Prompt_username",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_Shell_cmd",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_read_file(char const*)::current_file",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_text_console_to_utf8",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_text_utf8_to_console",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql.c csql_write_file(char const*, int)::current_file",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "csql_support.c csql_get_real_path::real_path",
      "the csql client's: the server's csql requests do not reach the commands that write it"
    },
    {
      "db_admin.c db_Connect_order",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_admin.c db_Delayed_hosts_count",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_admin.c db_Host_status_list",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_admin.c db_Max_num_delayed_hosts_lookup",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_admin.c db_Preferred_hosts",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_admin.c prev_sigfpe_handler",
      "connect host lists: set only by ux_database_connect, which a session of the server does not reach"
    },
    {
      "db_method_static.cpp db_static_links",
      "set at server boot (db_install_static_methods, dl_initiate_module); native methods are refused in the server (ADR 0049)"
    },
    {
      "driver_session.cpp cubconn::adoption::driver_session_run(cubconn::adoption::session_params, cubthread::entry*)::stmt_cache_lent",
      "a std::once_flag: the first session lends the statement cache's operations to the routines (std::call_once)"
    },
    {
      "driver_session.cpp cubconn::adoption::session_Entry_manager",
      "an object with no data members: its steps act on the thread entry each session thread passes in"
    },
#if !defined (NDEBUG)
    // under #if !defined (NDEBUG) in driver_session.cpp: a release build has neither
    {
      "driver_session.cpp cubconn::adoption::tls_Layout",
      "optdebug only: filled once under tls_Layout_once at the first session thread's start, read after"
    },
    {
      "driver_session.cpp cubconn::adoption::tls_Layout_once",
      "the std::once_flag of tls_Layout"
    },
#endif
    {
      "dynamic_load.c dl_Debug",
      "set at server boot (db_install_static_methods, dl_initiate_module); native methods are refused in the server (ADR 0049)"
    },
    {
      "dynamic_load.c dl_Errno",
      "set at server boot (db_install_static_methods, dl_initiate_module); native methods are refused in the server (ADR 0049)"
    },
    {
      "dynamic_load.c dl_Loader",
      "set at server boot (db_install_static_methods, dl_initiate_module); native methods are refused in the server (ADR 0049)"
    },
    {
      "execute_statement.c cst_item_tbl",
      "no write after its static initialization"
    },
    {
      "func_type.cpp sig_json_arg_r_jval_or_empty",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_avg",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_benchmark",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_count",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_count_star",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_elt",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_generic",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_group_concat",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_insert_substring",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_arrayagg",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_contains",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_contains_path",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_keys",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_length",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_objectagg",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_json_search",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_lead_lag",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_median",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_ntile",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_percentile_cont",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_percentile_disc",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_regexp_count",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_regexp_instr",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_regexp_like",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_regexp_replace",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_regexp_substr",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_of_sum",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_bigint",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_bigint_arg_discrete",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_double_arg_number",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_double_arg_r_any",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_int_arg_any",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_int_arg_doc",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_int_arg_str",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_int_no_arg",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc_jpath",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc_r_jdoc",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc_r_jpath",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc_r_jpath_jval",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_jdoc_str_r_jpath",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_json_arg_r_jkey_jval_or_empty",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_multiset_arg_r_any",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_sequence_arg_r_any",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_set_arg_r_any",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_string_arg_jdoc",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_type0_arg_nr_or_str_discrete",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_type0_arg_scalar",
      "a table built at static initialization, then read"
    },
    {
      "func_type.cpp sig_ret_type0_arg_str",
      "a table built at static initialization, then read"
    },
    {
      "hide_password.cpp hide_password::check_lead_string_in_query(char**, char**, bool*, bool*)::method_name_str",
      "no write after its static initialization"
    },
    {
      "hide_password.cpp hide_password::check_lead_string_in_query(char**, char**, bool*, bool*)::second_cmd_str",
      "no write after its static initialization"
    },
    {
      "histogram_cl.cpp bind_refresh_generation",
      "a std::atomic in the server: each session increments and reads it in one step"
    },
    {
      "keyword.c functions",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
    {
      "keyword.c keywords",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
    {
      "keyword.c pt_find_function_name::finfo",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
#if !defined (NDEBUG)
    // under #ifndef NDEBUG in keyword.c: a release build has neither (the test and the objects share one NDEBUG)
    {
      "keyword.c pt_find_function_name::function_keyword_sorted_verified",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
    {
      "keyword.c pt_find_keyword(char const*)::keyword_sorted_verified",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
#endif
    {
      "keyword.c pt_find_keyword(char const*)::kinfo",
      "sorted once by a thread-safe local static initializer; the optdebug verify flag only reads"
    },
    {
      "load_db.c LOADDB_LOG_FILENAME_SUFFIX",
      "no write after its static initialization"
    },
    {
      "load_db.c LOAD_INDEX_MIN_SORT_BUFFER_PAGES_STRING",
      "no write after its static initialization"
    },
    {
      "locator_cl.c lc_Is_siginterrupt",
      "not written in the server (locator_set_sig_interrupt's SERVER_MODE branch)"
    },
    {
      "method_callback.cpp cubmethod::lent_stmt_cache",
      "set under std::call_once at the first session's start (driver_session.cpp stmt_cache_lent), read after"
    },
    {
      "object_template.c Assignment_area",
      "an AREA made once at server boot; area_alloc is lock-free in the server"
    },
    {
      "object_template.c Template_area",
      "an AREA made once at server boot; area_alloc is lock-free in the server"
    },
    {
      "parse_tree.c parser_id",
      "under parser_id_lock"
    },
    {
      "parse_tree.c parser_id_lock",
      "under parser_id_lock"
    },
    {
      "parse_tree.c pt_Reserved_name_table",
      "no write after its static initialization"
    },
    {
      "parse_tree_cl.c parent_parser",
      "no write after its static initialization"
    },
    {
      "parse_tree_cl.c pt_apply_f",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parse_tree_cl.c pt_apply_func_array",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parse_tree_cl.c pt_init_f",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parse_tree_cl.c pt_init_func_array",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parse_tree_cl.c pt_print_f",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parse_tree_cl.c pt_print_func_array",
      "filled at server boot by the first parser (showstmt_metadata_init in boot_initialize_client_modules), read after"
    },
    {
      "parser_support.c pt_check_enum_data_type::ignore_trailing_space",
      "no write after its static initialization"
    },
    {
      "query_bitset.c EMPTY_SET",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_bitset.c empty_set_words",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_graph.c QO_INFINITY",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c all_vtbls",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_follow_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_hash_join_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_idx_join_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_index_scan_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_merge_join_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_nl_join_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_seq_scan_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_set_follow_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_sort_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_planner.c qo_worst_plan_vtbl",
      "a table set at static initialization, then read (QO_INFINITY: !SERVER_MODE)"
    },
    {
      "query_replace.c qr_admin_warning",
      "written by the broker's qr command (qr_admin_begin, broker_admin_pub.c), which the server does not run"
    },
    {
      "query_replace.c qr_admin_note",
      "written by the broker's qr command (qr_admin_enable, called from broker_admin_pub.c), which the server does not run"
    },
    {
      "query_replace.c qr_norm_char_class",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_norm_fold",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_norm_glue",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_norm_id_close",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_norm_opid",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_parser_lang_ready",
      "built at static initialization, or by the broker's rule loading, which the server does not run"
    },
    {
      "query_replace.c qr_shared_lock",
      "mutex guarding the per-broker shared query-replace rule state list"
    },
    {
      "query_replace.c qr_shared_head",
      "process-wide per-broker query-replace rule state list, guarded by qr_shared_lock"
    },
    {
      "schema_manager.c Static_method_table",
      "set at server boot (db_install_static_methods, dl_initiate_module); native methods are refused in the server (ADR 0049)"
    },
    {
      "schema_manager.c sm_Root_class",
      "set at server boot (sm_init_root_class)"
    },
    {
      "schema_manager.c sm_Root_class_hfid",
      "set at server boot (sm_init_root_class)"
    },
    {
      "schema_manager.c sm_Root_class_name",
      "set at server boot (sm_init_root_class)"
    },
    {
      "log_applier.c la_Run_module_create",
      "written by the modules' registrations at static initialization only"
    },
    {
      "log_applier.c la_Run_module_destroy",
      "written by the modules' registrations at static initialization only"
    },
    {
      "log_applier.c la_run_process()::once",
      "a unit build's only: the run of a test that calls the applier out of any run, made once (std::call_once)"
    },
    {
      "log_applier.c la_run_process()::run",
      "a unit build's only: the run of a test that calls the applier out of any run, made once (std::call_once)"
    },
    {
      "show_meta.c metadata_of_access_status()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_active_log_header()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_archive_log_header()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_full_timezones()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_global_critical_sections()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_capacity(SHOW_ONLY_ALL)::md_all",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_capacity(SHOW_ONLY_ALL)::md_only",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_header(SHOW_ONLY_ALL)::md_all",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_header(SHOW_ONLY_ALL)::md_only",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_oos(SHOW_ONLY_ALL)::md_all",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_heap_oos(SHOW_ONLY_ALL)::md_only",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_index_capacity(SHOW_ONLY_ALL)::md_all",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_index_capacity(SHOW_ONLY_ALL)::md_only",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_index_header(SHOW_ONLY_ALL)::md_all",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_index_header(SHOW_ONLY_ALL)::md_only",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_job_queues()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_page_buffer_status()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_slotted_page_header()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_slotted_page_slots()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_threads()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_timezones()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_tran_tables()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_volume_header()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c metadata_of_writeset_status()::md",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c show_Inited",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "show_meta.c show_Metas",
      "built once at server boot (showstmt_metadata_init)"
    },
    {
      "sp_catalog.cpp sp_args_entry_names",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp sp_builtin_definition",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp sp_code_entry_names",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp sp_entry_names",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp std::__detail::_AnyMatcher<std::regex_traits<char>, false, false, false>::operator()(char) const::__nul",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp std::__detail::_AnyMatcher<std::regex_traits<char>, false, false, true>::operator()(char) const::__nul",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp std::__detail::_AnyMatcher<std::regex_traits<char>, false, true, false>::operator()(char) const::__nul",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp std::__detail::_AnyMatcher<std::regex_traits<char>, false, true, true>::operator()(char) const::__nul",
      "no write after its static initialization"
    },
    {
      "sp_catalog.cpp std::regex_traits<char>::lookup_collatename<char const*>(char const*, char const*) const::__collatenames",
      "no write after its static initialization"
    },
    {
      "stream_client.c stream_client_kind_registered()::registered",
      "a thread-safe local static initializer"
    },
    {
      "stream_client.c stream_client_kind_table()::table",
      "a thread-safe local static initializer"
    },
    {
      "trigger_manager.c EVAL_PREFIX",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c EVAL_SUFFIX",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION_BLOCK",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION_BLOCK_SP",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION_OLD",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION_TIME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ACTION_TYPE",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_ATTRIBUTE",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CLASS",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CLASS_ATTRIBUTE",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_COMMENT",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CONDITION",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CONDITION_TIME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CONDITION_TYPE",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_CREATED_TIME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_EVENT",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_NAME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_OWNER",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_PRIORITY",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_PROPERTIES",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_STATUS",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_UNIQUE_NAME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_ATT_UPDATED_TIME",
      "no write after its static initialization"
    },
    {
      "trigger_manager.c TR_CLASS_NAME",
      "no write after its static initialization"
    },
    {
      "unload_object.c g_update_hash_cs_lock",
      "a lock, or under util_Sv_tde_mutex"
    },
    {
      "unload_object.c prohibited_classes",
      "no write after its static initialization"
    },
    {
      "util_cs.c util_Sv_tde_mutex",
      "a lock, or under util_Sv_tde_mutex"
    },
    {
      "util_cs.c util_Sv_tde_since",
      "a lock, or under util_Sv_tde_mutex"
    },
    {
      "work_space.c Objlist_area",
      "an AREA made once at server boot; area_alloc is lock-free in the server"
    }
  };

  std::string run (const std::string &command)
  {
    std::string out;
    std::unique_ptr<FILE, int (*) (FILE *)> pipe (popen (command.c_str (), "r"), pclose);
    if (!pipe)
      {
	return out;
      }
    char buffer[4096];
    size_t n;
    while ((n = fread (buffer, 1, sizeof (buffer), pipe.get ())) > 0)
      {
	out.append (buffer, n);
      }
    return out;
  }

  std::string demangle (const std::string &name)
  {
    int status = 0;
    char *text = abi::__cxa_demangle (name.c_str (), nullptr, nullptr, &status);
    std::string result = (status == 0 && text != nullptr) ? text : name;
    free (text);
    return result;
  }

  // the writable, not thread_local data objects of one object file
  std::vector<std::string> shared_objects (const fs::path &object)
  {
    std::map<std::string, std::string> sections;
    std::istringstream headers (run ("readelf -SW '" + object.string () + "'"));
    const std::regex section (R"(^\s*\[\s*(\d+)\]\s+(\S+))");
    for (std::string line; std::getline (headers, line);)
      {
	std::smatch m;
	if (std::regex_search (line, m, section))
	  {
	    sections[m[1]] = m[2];
	  }
      }
    std::vector<std::string> found;
    std::istringstream symbols (run ("readelf -sW '" + object.string () + "'"));
    for (std::string line; std::getline (symbols, line);)
      {
	std::istringstream fields (line);
	std::vector<std::string> f;
	for (std::string w; fields >> w;)
	  {
	    f.push_back (w);
	  }
	if (f.size () < 8 || f[3] != "OBJECT")
	  {
	    continue;
	  }
	const std::string sec = sections.count (f[6]) ? sections[f[6]] : f[6];
	if ((sec.rfind (".data", 0) != 0 && sec.rfind (".bss", 0) != 0) || sec.rfind (".data.rel.ro", 0) == 0)
	  {
	    continue;
	  }
	const std::string name = demangle (f[7]);
	if (name.rfind ("DW.ref.", 0) == 0 || name.rfind ("guard variable", 0) == 0
	    || name == "cubconn::statistics::worker_to_string")
	  {
	    continue;		// the compiler's and the runtime's
	  }
	found.push_back (name);
      }
    return found;
  }
}

TEST (FoldStatics, EveryProcessVariableOfThreadedCodeIsSafeToShare)
{
  const fs::path objects = FOLD_STATICS_OBJECT_DIR;
  std::map<std::string, fs::path> by_source;
  for (const auto &entry : fs::recursive_directory_iterator (objects))
    {
      const std::string name = entry.path ().filename ().string ();
      if (name.size () > 2 && name.compare (name.size () - 2, 2, ".o") == 0)
	{
	  by_source[name.substr (0, name.size () - 2)] = entry.path ();
	}
    }
  std::set<std::string> seen;
  std::ostringstream unknown;
  for (const char *source : SOURCES)
    {
      const auto it = by_source.find (source);
      ASSERT_NE (it, by_source.end ()) << "no object of " << source << " under " << objects;
      for (const auto &name : shared_objects (it->second))
	{
	  // a unit test's hook (CUBRID_UNIT_TEST_ENABLED): no release or optdebug build of the server has it
	  if (name.rfind ("bridge_", 0) == 0 || name.find ("::bridge_") != std::string::npos)
	    {
	      continue;
	    }
	  const std::string key = std::string (source) + " " + name;
	  seen.insert (key);
	  if (SHARED.count (key) == 0)
	    {
	      unknown << "  " << key << "\n";
	    }
	}
    }
  EXPECT_TRUE (unknown.str ().empty ()) << "process variables of code the server's threads run at once, with no "
					"reason they are safe to share:\n" << unknown.str ();
  std::ostringstream stale;
  for (const auto &kv : SHARED)
    {
      if (seen.count (kv.first) == 0)
	{
	  stale << "  " << kv.first << "\n";
	}
    }
  EXPECT_TRUE (stale.str ().empty ()) << "entries of the table that are no longer process variables:\n" << stale.str ();
}

// A thin command tool's request runs on a thread of the server: what a utility it asks for prints goes into the
// tool's streams (util_server_stdout (), util_server_stderr (), UTIL_SERVER_TOOL_STREAMS of utility.h), and
// what the client half under a thin csql prints goes into the csql's stdout and stderr (CSC_CLIENT_CONSOLE of
// client_session_context.hpp), never into the server's own stdout or stderr, which nobody reads. This test
// reads the server library's objects of the client and utility code (SOURCES, and the files below that the server
// compiled before too) and lists every function that writes to the process's stdout or stderr itself: each must be
// in the table below, with the reason no tool's request reaches it.
namespace
{
  const char *const CONSOLE_SOURCES[] =
  {
    "ini_parser.c",
    "load_common.cpp",
    "util_common.c"
  };

  // "<source> <function>", or "<source>" for every function of the file
  const std::map<std::string, std::string> CONSOLE_ALLOWED =
  {
    {
      "broker_filename.c manage_cubrid_conf",
      "called by cubrid broker's start, stop, on and off (broker_admin_pub.c), never in the server"
    },
    {
      "client_session_context.cpp csc_render_stdout",
      "the server's own stdout, for a thread that runs no csql's request and no tool's utility"
    },
    {
      "func_type.cpp pt_eval_prop_self_check_funcs",
      "a debug build's check of its table, run by the client libraries only (parser_create_parser)"
    },
    {
      "log_applier.c",
      "the HA applier, a daemon of the server that runs for no tool's request"
    },
    {
      "type_checking.c pt_eval_prop_check_overload",
      "a debug build's check of its table, run by the client libraries only (parser_create_parser)"
    },
    {
      "type_checking.c pt_eval_prop_self_check_ops",
      "a debug build's check of its table, run by the client libraries only (parser_create_parser)"
    },
    {
      "util_common.c util_make_ha_conf",
      "called by cubrid heartbeat and the SA tools, never in the server"
    },
    {
      "util_common.c util_print_deprecated",
      "called by a tool's own option parsing (addvoldb), never in the server"
    },
    {
      "util_common.c util_print_usage",
      "called by cub_admin for a command line that it cannot parse, never in the server"
    },
    {
      "util_cs.c util_server_stderr",
      "the server's own stderr, for a thread that runs no tool's utility"
    }
  };

  // "<function> <symbol>" of each write of one object file to the process's stdout or stderr
  std::set<std::string> console_writes (const fs::path &object)
  {
    static const std::set<std::string> streams = {"stdout", "stderr", "printf", "vprintf", "puts", "putchar", "perror"};
    std::set<std::string> found;
    std::istringstream text (run ("objdump -dr --no-show-raw-insn '" + object.string () + "'"));
    const std::regex function (R"(^[0-9a-f]+ <(.+)>:$)");
    const std::regex reloc (R"(R_X86_64_\S+\s+([A-Za-z_][A-Za-z0-9_]*))");
    std::string current;
    for (std::string line; std::getline (text, line);)
      {
	std::smatch m;
	if (std::regex_search (line, m, function))
	  {
	    current = demangle (m[1].str ().substr (0, m[1].str ().find ('.')));
	    current = current.substr (0, current.find ('('));
	  }
	else if (std::regex_search (line, m, reloc) && streams.count (m[1]) != 0)
	  {
	    found.insert (current + " " + m[1].str ());
	  }
      }
    return found;
  }
}

TEST (FoldToolConsole, EveryWriteOfAToolsRequestGoesToTheTool)
{
  const fs::path objects = FOLD_STATICS_OBJECT_DIR;
  std::map<std::string, fs::path> by_source;
  for (const auto &entry : fs::recursive_directory_iterator (objects))
    {
      const std::string name = entry.path ().filename ().string ();
      if (name.size () > 2 && name.compare (name.size () - 2, 2, ".o") == 0)
	{
	  by_source[name.substr (0, name.size () - 2)] = entry.path ();
	}
    }
  std::set<std::string> sources (std::begin (SOURCES), std::end (SOURCES));
  sources.insert (std::begin (CONSOLE_SOURCES), std::end (CONSOLE_SOURCES));
  std::set<std::string> seen;
  std::ostringstream unknown;
  for (const std::string &source : sources)
    {
      const auto it = by_source.find (source);
      ASSERT_NE (it, by_source.end ()) << "no object of " << source << " under " << objects;
      for (const auto &write : console_writes (it->second))
	{
	  const std::string function = source + " " + write.substr (0, write.rfind (' '));
	  seen.insert (function);
	  seen.insert (source);
	  if (CONSOLE_ALLOWED.count (function) == 0 && CONSOLE_ALLOWED.count (source) == 0)
	    {
	      unknown << "  " << source << " " << write << "\n";
	    }
	}
    }
  EXPECT_TRUE (unknown.str ().empty ()) << "writes to the server's own stdout or stderr in the code of a tool's "
					"request:\n" << unknown.str ();
  std::ostringstream stale;
  for (const auto &kv : CONSOLE_ALLOWED)
    {
      if (seen.count (kv.first) == 0)
	{
	  stale << "  " << kv.first << "\n";
	}
    }
  EXPECT_TRUE (stale.str ().empty ()) << "entries of the table that no longer write to stdout or stderr:\n"
				      << stale.str ();
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
