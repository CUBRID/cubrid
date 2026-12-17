#
#  Copyright 2008 Search Solution Corporation
#  Copyright 2016 CUBRID Corporation
# 
#   Licensed under the Apache License, Version 2.0 (the "License");
#   you may not use this file except in compliance with the License.
#   You may obtain a copy of the License at
# 
#       http://www.apache.org/licenses/LICENSE-2.0
# 
#   Unless required by applicable law or agreed to in writing, software
#   distributed under the License is distributed on an "AS IS" BASIS,
#   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#   See the License for the specific language governing permissions and
#   limitations under the License.
# 
#
set(EXECUTABLE_SOURCES
  ${EXECUTABLES_DIR}/csql.c
  ${EXECUTABLES_DIR}/csql_session.c
  ${EXECUTABLES_DIR}/csql_result.c
  ${EXECUTABLES_DIR}/csql_support.c
  ${EXECUTABLES_DIR}/csql_result_format.c
  ${EXECUTABLES_DIR}/csql_wire.c
  ${EXECUTABLES_DIR}/extract_schema.cpp
  ${EXECUTABLES_DIR}/util_sa.c
  ${EXECUTABLES_DIR}/util_cs.c
  ${EXECUTABLES_DIR}/checksumdb.c
  ${EXECUTABLES_DIR}/util_common.c
  ${EXECUTABLES_DIR}/compactdb.c
  ${EXECUTABLES_DIR}/compactdb_cl.c
  ${EXECUTABLES_DIR}/compactdb_common.c
  ${EXECUTABLES_DIR}/unloaddb.c
  ${EXECUTABLES_DIR}/unload_object.c
  ${EXECUTABLES_DIR}/unload_object_file.c
  ${EXECUTABLES_DIR}/unload_schema.c
  ${EXECUTABLES_DIR}/file_hash.c
  )

set(EXECUTABLE_HEADERS
  ${EXECUTABLES_DIR}/extract_schema.hpp
  )

set(COMPAT_SOURCES
  ${COMPAT_DIR}/cnv.c
  ${COMPAT_DIR}/db_admin.c
  ${COMPAT_DIR}/db_class.c
  ${COMPAT_DIR}/db_date.c
  ${COMPAT_DIR}/db_elo.c
  ${COMPAT_DIR}/db_info.c
  ${COMPAT_DIR}/db_function.cpp
  ${COMPAT_DIR}/db_json.cpp
  ${COMPAT_DIR}/db_json_allocator.cpp
  ${COMPAT_DIR}/db_json_path.cpp
  ${COMPAT_DIR}/db_json_types_internal.cpp
  ${COMPAT_DIR}/db_macro.c
  ${COMPAT_DIR}/db_method_static.cpp
  ${COMPAT_DIR}/db_obj.c
  ${COMPAT_DIR}/db_old.c
  ${COMPAT_DIR}/db_query.c
  ${COMPAT_DIR}/db_set.c
  ${COMPAT_DIR}/db_stmt_cache.cpp
  ${COMPAT_DIR}/db_temp.c
  ${COMPAT_DIR}/db_value_printer.cpp
  ${COMPAT_DIR}/db_vdb.c
  ${COMPAT_DIR}/db_virt.c
  ${COMPAT_DIR}/dbtype_function.c
  )
set(COMPAT_SOURCES_C
  ${COMPAT_DIR}/dbtype_function.c
  )

set(BASE_SOURCES
  ${BASE_DIR}/bit.c
  ${BASE_DIR}/dynamic_array.c
  ${BASE_DIR}/porting.c
  ${BASE_DIR}/area_alloc.c
  ${BASE_DIR}/fixed_alloc.c
  ${BASE_DIR}/filesys_temp.cpp
  ${BASE_DIR}/mem_block.cpp
  ${BASE_DIR}/memory_private_allocator.cpp
  ${BASE_DIR}/memory_alloc.c
  ${BASE_DIR}/databases_file.c
  ${BASE_DIR}/encryption.c
  ${BASE_DIR}/sha1.c
  ${BASE_DIR}/base64.c
  ${BASE_DIR}/error_context.cpp
  ${BASE_DIR}/error_manager.c
  ${BASE_DIR}/language_support.c
  ${BASE_DIR}/locale_support.c
  ${BASE_DIR}/xml_parser.c
  ${BASE_DIR}/uca_support.c
  ${BASE_DIR}/unicode_support.c
  ${BASE_DIR}/memory_hash.c
  ${BASE_DIR}/packer.cpp
  ${BASE_DIR}/hide_password.cpp
  ${BASE_DIR}/get_clock_freq.c
  ${BASE_DIR}/perf.cpp
  ${BASE_DIR}/perf_monitor.c
  ${BASE_DIR}/perf_monitor_trackers.cpp
  ${BASE_DIR}/pinnable_buffer.cpp
  ${BASE_DIR}/pinning.cpp
  ${BASE_DIR}/printer.cpp
  ${BASE_DIR}/process_util.c
  ${BASE_DIR}/ini_parser.c
  ${BASE_DIR}/system_parameter.c
  ${BASE_DIR}/fault_injection.c
  ${BASE_DIR}/release_string.c
  ${BASE_DIR}/stack_dump.c
  ${BASE_DIR}/message_catalog.c
  ${BASE_DIR}/object_representation_sr.c
  ${BASE_DIR}/mprec.c
  ${BASE_DIR}/dtoa.c
  ${BASE_DIR}/chartype.c
  ${BASE_DIR}/util_func.c
  ${BASE_DIR}/intl_support.c
  ${BASE_DIR}/json_builder.cpp
  ${BASE_DIR}/environment_variable.c
  ${BASE_DIR}/misc_string.c
  ${BASE_DIR}/string_buffer.cpp
  ${BASE_DIR}/variable_string.c
  ${BASE_DIR}/cubrid_getopt_long.c
  ${BASE_DIR}/binaryheap.c
  ${BASE_DIR}/tsc_timer.c
  ${BASE_DIR}/locale_helper.cpp
  ${BASE_DIR}/lock_free.c
  ${BASE_DIR}/lockfree_bitmap.cpp
  ${BASE_DIR}/lockfree_hashmap.cpp
  ${BASE_DIR}/lockfree_transaction_descriptor.cpp
  ${BASE_DIR}/lockfree_transaction_table.cpp
  ${BASE_DIR}/lockfree_transaction_system.cpp
  ${BASE_DIR}/fileline_location.cpp
  ${BASE_DIR}/resource_tracker.cpp
  ${BASE_DIR}/tz_compile.c
  ${BASE_DIR}/tz_support.c
  ${BASE_DIR}/ddl_log.c
  ${BASE_DIR}/ifsys.cpp
  ${BASE_DIR}/filesys_parser.cpp
  ${BASE_DIR}/cgroup.cpp
  ${BASE_DIR}/resources.cpp
  )
set(BASE_HEADERS
  ${BASE_DIR}/compressor.hpp
  ${BASE_DIR}/error_code.h
  ${BASE_DIR}/error_context.hpp
  ${BASE_DIR}/error_manager.h
  ${BASE_DIR}/extensible_array.hpp
  ${BASE_DIR}/fileline_location.hpp
  ${BASE_DIR}/filesys.hpp
  ${BASE_DIR}/filesys_temp.hpp
  ${BASE_DIR}/locale_helper.hpp
  ${BASE_DIR}/lockfree_address_marker.hpp
  ${BASE_DIR}/lockfree_bitmap.hpp
  ${BASE_DIR}/lockfree_freelist.hpp
  ${BASE_DIR}/lockfree_hashmap.hpp
  ${BASE_DIR}/lockfree_transaction_def.hpp
  ${BASE_DIR}/lockfree_transaction_descriptor.hpp
  ${BASE_DIR}/lockfree_transaction_reclaimable.hpp
  ${BASE_DIR}/lockfree_transaction_table.hpp
  ${BASE_DIR}/lockfree_transaction_system.hpp
  ${BASE_DIR}/mem_block.hpp
  ${BASE_DIR}/memory_private_allocator.cpp
  ${BASE_DIR}/msgcat_set_log.hpp
  ${BASE_DIR}/packable_object.hpp
  ${BASE_DIR}/packer.hpp
  ${BASE_DIR}/perf.hpp
  ${BASE_DIR}/perf_monitor.h
  ${BASE_DIR}/perf_monitor_trackers.hpp
  ${BASE_DIR}/perf_def.hpp
  ${BASE_DIR}/pinning.hpp
  ${BASE_DIR}/pinnable_buffer.hpp
  ${BASE_DIR}/porting_inline.hpp
  ${BASE_DIR}/printer.hpp
  ${BASE_DIR}/resource_tracker.hpp
  ${BASE_DIR}/scope_exit.hpp
  ${BASE_DIR}/fixed_size_allocator.hpp
  ${BASE_DIR}/byte_span_writer.hpp
  ${BASE_DIR}/ifsys.hpp
  ${BASE_DIR}/filesys_parser.hpp
  ${BASE_DIR}/cgroup.hpp
  ${BASE_DIR}/resources.hpp
  )

set(HEAPLAYER_SOURCES
  ${HEAPLAYERS_DIR}/customheaps.cpp
  ${HEAPLAYERS_DIR}/lea_heap.c
  )

set(CONNECTION_SOURCES
  ${CONNECTION_DIR}/connection_cl.cpp
  ${CONNECTION_DIR}/connection_globals.c
  ${CONNECTION_DIR}/connection_list_cl.cpp
  ${CONNECTION_DIR}/client_support.cpp
  ${CONNECTION_DIR}/connection_support.cpp
  ${CONNECTION_DIR}/host_lookup.c
  )

set(CONNECTION_HEADERS
  ${CONNECTION_DIR}/connection_support.hpp
  )

set(COMMUNICATION_SOURCES
  ${COMMUNICATION_DIR}/network_callback_cl.cpp
  ${COMMUNICATION_DIR}/network_callback_sr.cpp
  ${COMMUNICATION_DIR}/network_interface_cl.c
  ${COMMUNICATION_DIR}/network_histogram.cpp
  ${COMMUNICATION_DIR}/stream_session.cpp
  ${COMMUNICATION_DIR}/stream_handle.cpp
  ${COMMUNICATION_DIR}/stream_client.c
  ${COMMUNICATION_DIR}/stream_debug_echo.cpp
  )

set(DEBUGGING_HEADERS
  ${DEBUGGING_DIR}/type_helper.hpp
  )

set(MONITOR_SOURCES
  ${MONITOR_DIR}/monitor_collect.cpp
  ${MONITOR_DIR}/monitor_registration.cpp
  ${MONITOR_DIR}/monitor_statistic.cpp
  ${MONITOR_DIR}/monitor_transaction.cpp
)

set(MONITOR_HEADERS
  ${MONITOR_DIR}/monitor_collect.hpp
  ${MONITOR_DIR}/monitor_definition.hpp
  ${MONITOR_DIR}/monitor_registration.hpp
  ${MONITOR_DIR}/monitor_statistic.hpp
  ${MONITOR_DIR}/monitor_transaction.hpp
)

set(PARSER_SOURCES
  ${BISON_csql_grammar_OUTPUTS}
  ${FLEX_csql_lexer_OUTPUTS}
  ${PARSER_DIR}/cnf.c
  ${PARSER_DIR}/compile.c
  ${PARSER_DIR}/double_byte_support.c
  ${PARSER_DIR}/func_type.cpp
  ${PARSER_DIR}/keyword.c
  ${PARSER_DIR}/method_transform.c
  ${PARSER_DIR}/name_resolution.c
  ${PARSER_DIR}/parse_dbi.c
  ${PARSER_DIR}/parse_evaluate.c
  ${PARSER_DIR}/parse_tree.c
  ${PARSER_DIR}/parse_tree_cl.c
  ${PARSER_DIR}/parse_type.cpp
  ${PARSER_DIR}/parser_allocator.cpp
  ${PARSER_DIR}/parser_support.c
  ${PARSER_DIR}/query_result.c
  ${PARSER_DIR}/scanner_support.c
  ${PARSER_DIR}/semantic_check.c
  ${PARSER_DIR}/show_meta.c
  ${PARSER_DIR}/type_checking.c
  ${PARSER_DIR}/view_transform.c
  ${PARSER_DIR}/xasl_regu_alloc.cpp
  ${PARSER_DIR}/xasl_generation.c
  )
set(PARSER_HEADERS
  ${PARSER_DIR}/func_type.hpp
  ${PARSER_DIR}/parse_type.hpp
  ${PARSER_DIR}/parser_allocator.hpp
  ${PARSER_DIR}/xasl_regu_alloc.hpp
  )

set(OPTIMIZER_SOURCES
  ${OPTIMIZER_DIR}/query_bitset.c
  ${OPTIMIZER_DIR}/query_graph.c
  ${OPTIMIZER_DIR}/query_planner.c
  ${OPTIMIZER_DIR}/plan_generation.c
  )

set(REWRITER_SOURCES
  ${REWRITER_DIR}/query_rewrite_auto_parameterize.c
  ${REWRITER_DIR}/query_rewrite_subquery.c
  ${REWRITER_DIR}/query_rewrite_select.c
  ${REWRITER_DIR}/query_rewrite_set.c
  ${REWRITER_DIR}/query_rewrite_term.c
  ${REWRITER_DIR}/query_rewrite.c
  )

set(QUERY_SOURCES
  ${QUERY_DIR}/arithmetic.c
  ${QUERY_DIR}/crypt_opfunc.c
  ${QUERY_DIR}/cursor.c
  ${QUERY_DIR}/execute_schema.c
  ${QUERY_DIR}/execute_statement.c
  ${QUERY_DIR}/fetch.c
  ${QUERY_DIR}/fetch_arith_ops.c
  ${QUERY_DIR}/filter_pred_cache.c
  ${QUERY_DIR}/list_file.c
  ${QUERY_DIR}/qfile_tuple_layout.c
  ${QUERY_DIR}/dblink_scan.c
  ${QUERY_DIR}/dblink_2pc.c
  ${QUERY_DIR}/dblink_2pc_daemon.c
  ${QUERY_DIR}/dblink_global_tran_catalog.c
  ${QUERY_DIR}/numeric_opfunc.c
  ${QUERY_DIR}/partition.c
  ${QUERY_DIR}/query_aggregate.cpp
  ${QUERY_DIR}/query_hash_scan.c
  ${QUERY_DIR}/query_hash_join.c
  ${QUERY_DIR}/query_analytic.cpp
  ${QUERY_DIR}/query_cl.c
  ${QUERY_DIR}/query_dump.c
  ${QUERY_DIR}/query_evaluator.c
  ${QUERY_DIR}/query_executor.c
  ${QUERY_DIR}/query_manager.c
  ${QUERY_DIR}/expr_batch.c
  ${QUERY_DIR}/expr_compile.c
  ${QUERY_DIR}/query_opfunc.c
  ${QUERY_DIR}/query_reevaluation.cpp
  ${QUERY_DIR}/regu_var.cpp
  ${QUERY_DIR}/scan_json_table.cpp
  ${QUERY_DIR}/scan_manager.c
  ${QUERY_DIR}/serial.c
  ${QUERY_DIR}/set_scan.c
  ${QUERY_DIR}/show_scan.c
  ${QUERY_DIR}/subquery_cache.c
  ${QUERY_DIR}/memoize.cpp
  ${QUERY_DIR}/stream_to_xasl.c
  ${QUERY_DIR}/domain_rules.c
  ${QUERY_DIR}/string_opfunc.c
  ${QUERY_DIR}/string_regex.cpp
  ${QUERY_DIR}/string_regex_std.cpp
  ${QUERY_DIR}/string_regex_re2.cpp
  ${QUERY_DIR}/vacuum.c
  ${QUERY_DIR}/vacuum_oos.cpp
  ${QUERY_DIR}/xasl_cache.c
  ${QUERY_DIR}/xasl_to_stream.c
  )
set(QUERY_HEADERS
  ${QUERY_DIR}/like_match_lockstep.i
  ${QUERY_DIR}/query_aggregate.hpp
  ${QUERY_DIR}/query_hash_scan.h
  ${QUERY_DIR}/query_hash_join.h
  ${QUERY_DIR}/query_analytic.hpp
  ${QUERY_DIR}/query_monitoring.hpp
  ${QUERY_DIR}/query_reevaluation.hpp
  ${QUERY_DIR}/scan_json_table.hpp
  ${QUERY_DIR}/memoize.hpp
  )

set(OBJECT_SOURCES
  ${OBJECT_DIR}/authenticate.c
  ${OBJECT_DIR}/authenticate_access_auth.cpp
  ${OBJECT_DIR}/authenticate_cache.cpp
  ${OBJECT_DIR}/authenticate_context.cpp
  ${OBJECT_DIR}/authenticate_access_class.cpp
  ${OBJECT_DIR}/authenticate_grant.cpp
  ${OBJECT_DIR}/authenticate_owner.cpp
  ${OBJECT_DIR}/authenticate_password.cpp
  ${OBJECT_DIR}/authenticate_access_user.cpp
  ${OBJECT_DIR}/authenticate_migration.cpp
  ${OBJECT_DIR}/class_description.cpp
  ${OBJECT_DIR}/class_object.c
  ${OBJECT_DIR}/elo.c
  ${OBJECT_DIR}/identifier_store.cpp
  ${OBJECT_DIR}/lob_locator.cpp
  ${OBJECT_DIR}/object_description.cpp
  ${OBJECT_DIR}/object_domain.c
  ${OBJECT_DIR}/object_domain_convert.cpp
  ${OBJECT_DIR}/object_accessor.c
  ${OBJECT_DIR}/object_primitive.c
  ${OBJECT_DIR}/object_print.c
  ${OBJECT_DIR}/object_printer.cpp
  ${OBJECT_DIR}/object_print_util.cpp
  ${OBJECT_DIR}/object_representation.c
  ${BASE_DIR}/replication_key.c
  ${OBJECT_DIR}/object_template.c
  ${OBJECT_DIR}/quick_fit.c
  ${OBJECT_DIR}/schema_class_truncator.cpp
  ${OBJECT_DIR}/schema_manager.c
  ${OBJECT_DIR}/schema_system_catalog.cpp
  ${OBJECT_DIR}/schema_system_catalog_install.cpp
  ${OBJECT_DIR}/schema_system_catalog_install_query_spec.cpp
  ${OBJECT_DIR}/schema_system_metadata_builder.cpp
  ${OBJECT_DIR}/schema_system_metadata_definition.cpp
  ${OBJECT_DIR}/schema_template.c
  ${OBJECT_DIR}/sensitivity_label.cpp
  ${OBJECT_DIR}/set_object.c
  ${OBJECT_DIR}/transform.c
  ${OBJECT_DIR}/transform_cl.c
  ${OBJECT_DIR}/trigger_description.cpp
  ${OBJECT_DIR}/trigger_manager.c
  ${OBJECT_DIR}/virtual_object.c
  ${OBJECT_DIR}/work_space.c
  ${OBJECT_DIR}/schema_information_schema.cpp
  ${OBJECT_DIR}/schema_information_schema_install.cpp
  ${OBJECT_DIR}/schema_information_schema_install_query_spec.cpp
  )
set(OBJECT_HEADERS
  ${OBJECT_DIR}/lob_locator.hpp
)

set(SP_SOURCES
  ${SP_DIR}/jsp_cl.cpp
  ${SP_DIR}/sp_context_rules.cpp
  ${SP_DIR}/method_invoke_group.cpp
  ${SP_DIR}/pl_connection.cpp
  ${SP_DIR}/pl_compile_handler.cpp
  ${SP_DIR}/pl_execution_stack_context.cpp
  ${SP_DIR}/pl_executor.cpp
  ${SP_DIR}/pl_query_cursor.cpp
  ${SP_DIR}/pl_session.cpp
  ${SP_DIR}/pl_signature.cpp
  ${SP_DIR}/pl_comm.c
  ${SP_DIR}/pl_file.c
  ${SP_DIR}/pl_sr.cpp
  ${SP_DIR}/sp_catalog.cpp
  ${SP_DIR}/sp_code.cpp
  )

set(SP_HEADERS
  ${SP_DIR}/pl_connection.hpp
  ${SP_DIR}/pl_execution_stack_context.hpp
  ${SP_DIR}/pl_signature.hpp
  ${SP_DIR}/pl_struct_compile.cpp
)

set(PARALLEL_SCAN_SOURCES
  ${PARALLEL_SCAN_DIR}/px_scan_checker.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_instnum.cpp
  )

set(PARALLEL_SCAN_HEADERS
  ${PARALLEL_QUERY_DIR}/px_sp_eligibility.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_checker.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_instnum.hpp
  )

set(PARALLEL_QUERY_EXECUTE_SOURCES
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_checker.cpp
  )

set(PARALLEL_QUERY_EXECUTE_HEADERS
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_checker.hpp
  )

set(METHOD_SOURCES
  ${METHOD_DIR}/method_callback.cpp
  ${METHOD_DIR}/method_error.cpp
  ${METHOD_DIR}/method_scan.cpp
  ${METHOD_DIR}/method_struct_parameter_info.cpp
  ${METHOD_DIR}/method_struct_invoke.cpp
  ${METHOD_DIR}/method_struct_value.cpp
  ${METHOD_DIR}/method_struct_query.cpp
  ${METHOD_DIR}/method_struct_oid_info.cpp
  ${METHOD_DIR}/method_query_util.cpp
  ${METHOD_DIR}/method_query_handler.cpp
  ${METHOD_DIR}/method_oid_handler.cpp
  ${METHOD_DIR}/query_method.cpp
  )

set(THREAD_SOURCES
  ${THREAD_DIR}/critical_section_tracker.cpp
  ${THREAD_DIR}/thread_entry.cpp
  ${THREAD_DIR}/thread_entry_task.cpp
  ${THREAD_DIR}/thread_lockfree_hash_map.cpp
  ${THREAD_DIR}/thread_manager.cpp
  )
set(THREAD_HEADERS
  ${THREAD_DIR}/critical_section_tracker.hpp
  ${THREAD_DIR}/thread_compat.hpp
  ${THREAD_DIR}/thread_entry.hpp
  ${THREAD_DIR}/thread_lockfree_hash_map.hpp
  ${THREAD_DIR}/thread_manager.hpp
  )

set(TRANSACTION_SOURCES
  ${TRANSACTION_DIR}/boot_cl.c
  ${TRANSACTION_DIR}/boot_sr.c
  ${TRANSACTION_DIR}/client_credentials.cpp
  ${TRANSACTION_DIR}/flashback.c
  ${TRANSACTION_DIR}/locator.c
  ${TRANSACTION_DIR}/locator_cl.c
  ${TRANSACTION_DIR}/locator_sr.c
  ${TRANSACTION_DIR}/lock_group.cpp
  ${TRANSACTION_DIR}/lock_manager.c
  ${TRANSACTION_DIR}/lock_table.c
  ${TRANSACTION_DIR}/log_2pc.c
  ${TRANSACTION_DIR}/log_append.cpp
  ${TRANSACTION_DIR}/log_comm.c
  ${TRANSACTION_DIR}/log_compress.c
  ${TRANSACTION_DIR}/log_global.c
  ${TRANSACTION_DIR}/log_lsa.cpp
  ${TRANSACTION_DIR}/log_manager.c
  ${TRANSACTION_DIR}/log_page_buffer.c
  ${TRANSACTION_DIR}/log_postpone_cache.cpp
  ${TRANSACTION_DIR}/log_prior_inflight.cpp
  ${TRANSACTION_DIR}/log_recovery.c
  ${TRANSACTION_DIR}/log_recovery_redo.cpp
  ${TRANSACTION_DIR}/log_system_tran.cpp
  ${TRANSACTION_DIR}/log_tran_table.c
  ${WRITESET_DIR}/writeset.cpp
  ${WRITESET_DIR}/writeset_config.cpp
  ${WRITESET_DIR}/writeset_history.cpp
  ${WRITESET_DIR}/writeset_stat.cpp
  ${WRITESET_DIR}/writeset_key_hash.cpp
  ${WRITESET_DIR}/writeset_history_map.cpp
  ${WRITESET_DIR}/writeset_order.cpp
  ${WRITESET_DIR}/writeset_trace.cpp
  ${TRANSACTION_DIR}/log_writer.c
  ${TRANSACTION_DIR}/mvcc.c
  ${TRANSACTION_DIR}/mvcc_active_tran.cpp
  ${TRANSACTION_DIR}/mvcc_table.cpp
  ${TRANSACTION_DIR}/replication.c
  ${TRANSACTION_DIR}/recovery.c
  ${TRANSACTION_DIR}/transaction_cl.c
  ${TRANSACTION_DIR}/transaction_sr.c
  ${TRANSACTION_DIR}/transaction_exec_token.cpp
  ${TRANSACTION_DIR}/transaction_transient.cpp
  ${TRANSACTION_DIR}/wait_for_graph.c
  )
set(TRANSACTION_HEADERS
  ${TRANSACTION_DIR}/client_credentials.hpp
  ${TRANSACTION_DIR}/flashback.h
  ${TRANSACTION_DIR}/lock_deferred_wake.hpp
  ${TRANSACTION_DIR}/lock_group.hpp
  ${TRANSACTION_DIR}/log_2pc.h
  ${TRANSACTION_DIR}/log_append.hpp
  ${TRANSACTION_DIR}/log_archives.hpp
  ${TRANSACTION_DIR}/log_common_impl.h
  ${TRANSACTION_DIR}/log_lsa.hpp
  ${TRANSACTION_DIR}/log_postpone_cache.hpp
  ${TRANSACTION_DIR}/log_prior_inflight.hpp
  ${TRANSACTION_DIR}/log_prior_inflight_ring.hpp
  ${TRANSACTION_DIR}/log_reader.hpp
  ${TRANSACTION_DIR}/log_recovery.h
  ${TRANSACTION_DIR}/log_recovery_redo_perf.hpp
  ${TRANSACTION_DIR}/log_recovery_redo.hpp
  ${TRANSACTION_DIR}/log_recovery_redo_parallel.hpp
  ${TRANSACTION_DIR}/log_record.hpp
  ${TRANSACTION_DIR}/log_storage.hpp
  ${TRANSACTION_DIR}/log_system_tran.hpp
  ${TRANSACTION_DIR}/log_volids.hpp
  ${WRITESET_DIR}/writeset.hpp
  ${WRITESET_DIR}/writeset_history.hpp
  ${WRITESET_DIR}/writeset_history_map.hpp
  ${WRITESET_DIR}/writeset_stat.hpp
  ${WRITESET_DIR}/writeset_key_hash.hpp
  ${WRITESET_DIR}/writeset_types.hpp
  ${TRANSACTION_DIR}/mvcc.h
  ${TRANSACTION_DIR}/mvcc_active_tran.hpp
  ${TRANSACTION_DIR}/mvcc_table.hpp
  ${TRANSACTION_DIR}/transaction_global.hpp
  ${TRANSACTION_DIR}/transaction_exec_token.hpp
  ${TRANSACTION_DIR}/transaction_transient.hpp
  )

set(STORAGE_SOURCES
  ${STORAGE_DIR}/bestspace.cpp
  ${STORAGE_DIR}/bestspace_map.cpp
  ${STORAGE_DIR}/btree.c
  ${STORAGE_DIR}/btree_load.c
  ${STORAGE_DIR}/btree_lock.cpp
  ${STORAGE_DIR}/btree_sort.c
  ${STORAGE_DIR}/btree_sort_merge.cpp
  ${STORAGE_DIR}/btree_sort_radix.cpp
  ${STORAGE_DIR}/btree_unique.cpp
  ${STORAGE_DIR}/byte_order.c
  ${STORAGE_DIR}/catalog_class.c
  ${STORAGE_DIR}/compactdb_sr.c
  ${STORAGE_DIR}/disk_manager.c
  ${STORAGE_DIR}/double_write_buffer.cpp
  ${STORAGE_DIR}/es.c
  ${STORAGE_DIR}/es_common.c
  ${STORAGE_DIR}/es_owfs.c
  ${STORAGE_DIR}/es_posix.c
  ${STORAGE_DIR}/extendible_hash.c
  ${STORAGE_DIR}/external_sort.c
  ${STORAGE_DIR}/file_io.c
  ${STORAGE_DIR}/file_io_backup.c
  ${STORAGE_DIR}/file_manager.c
  ${STORAGE_DIR}/ftab_set.cpp
  ${STORAGE_DIR}/heap_file.c
  ${STORAGE_DIR}/heap_oos.cpp
  ${STORAGE_DIR}/heap_oos_value_ref.cpp
  ${STORAGE_DIR}/heap_pending_record.cpp
  ${STORAGE_DIR}/internal_lob_file.cpp
  ${STORAGE_DIR}/internal_lob_upload.cpp
  ${STORAGE_DIR}/internal_lob_stream_session.cpp
  ${STORAGE_DIR}/internal_lob_dml_session.cpp
  ${STORAGE_DIR}/oid.c
  ${STORAGE_DIR}/oos_file.cpp
  ${STORAGE_DIR}/oos_util.cpp
  ${STORAGE_DIR}/overflow_file.c
  ${STORAGE_DIR}/page_buffer.c
  ${STORAGE_DIR}/record_descriptor.cpp
  ${STORAGE_DIR}/slotted_page.c
  ${STORAGE_DIR}/statistics_cl.c
  ${STORAGE_DIR}/statistics_sr.c
  ${STORAGE_DIR}/statistics_ndv.c
  ${STORAGE_DIR}/storage_common.c
  ${STORAGE_DIR}/system_catalog.c
  ${STORAGE_DIR}/tde.c
  )
set(STORAGE_HEADERS
  ${STORAGE_DIR}/bestspace.hpp
  ${STORAGE_DIR}/bestspace_map.hpp
  ${STORAGE_DIR}/btree_lock.hpp
  ${STORAGE_DIR}/btree_unique.hpp
  ${STORAGE_DIR}/ftab_set.hpp
  ${STORAGE_DIR}/record_descriptor.hpp
)

set(SESSION_SOURCES
  ${SESSION_DIR}/session.c
  ${SESSION_DIR}/session_sr.c
  )

set(XASL_SOURCES
  ${XASL_DIR}/access_json_table.cpp
  ${XASL_DIR}/xasl_analytic.cpp
  ${XASL_DIR}/xasl_predicate.cpp
  ${XASL_DIR}/xasl_stream.cpp
  ${XASL_DIR}/xasl_unpack_info.cpp
  ${XASL_DIR}/xasl_iteration.cpp
  )
set(XASL_HEADERS
  ${XASL_DIR}/access_json_table.hpp
  ${XASL_DIR}/access_spec.hpp
  ${XASL_DIR}/compile_context.h
  ${XASL_DIR}/xasl_aggregate.hpp
  ${XASL_DIR}/xasl_analytic.hpp
  ${XASL_DIR}/xasl_unpack_info.hpp
  ${XASL_DIR}/xasl_predicate.hpp
  ${XASL_DIR}/xasl_stream.hpp
  ${XASL_DIR}/xasl_iteration.hpp
  )

set(HISTOGRAM_SOURCES
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_cl.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_reader.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/row_snapshot_cl.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_builder.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_sampler_sr.cpp
)
set(HISTOGRAM_HEADERS
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_cl.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/row_snapshot_cl.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_reader.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_builder.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_bucketizer.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_sampler_sr.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/reservoir_sampler.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/hyperloglog.hpp
)

set(LOADDB_SOURCES
  ${BISON_loader_grammar_OUTPUT_SOURCE}
  ${FLEX_loader_lexer_OUTPUTS}
  ${LOADDB_DIR}/load_class_registry.cpp
  ${LOADDB_DIR}/load_common.cpp
  ${LOADDB_DIR}/load_db.c
  ${LOADDB_DIR}/load_db_value_converter.cpp
  ${LOADDB_DIR}/load_driver.cpp
  ${LOADDB_DIR}/load_error_handler.cpp
  ${LOADDB_DIR}/load_object.c
  ${LOADDB_DIR}/load_object_table.c
  ${LOADDB_DIR}/load_sa_loader.cpp
  ${LOADDB_DIR}/load_semantic_helper.cpp
  )

set(LOADDB_HEADERS
  ${BISON_loader_grammar_OUTPUT_HEADER}
  ${LOADDB_DIR}/load_class_registry.hpp
  ${LOADDB_DIR}/load_common.hpp
  ${LOADDB_DIR}/load_db_value_converter.hpp
  ${LOADDB_DIR}/load_driver.hpp
  ${LOADDB_DIR}/load_error_handler.hpp
  ${LOADDB_DIR}/load_object.h
  ${LOADDB_DIR}/load_object_table.h
  ${LOADDB_DIR}/load_sa_loader.hpp
  ${LOADDB_DIR}/load_semantic_helper.hpp
  ${LOADDB_DIR}/internal_lob_stream_kind.h
  )

if(UNIX)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/tcp.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/dynamic_load.c)
else(UNIX)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/wintcp.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/rand.c)
endif(UNIX)

set_source_files_properties(${BISON_csql_grammar_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${FLEX_csql_lexer_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${BISON_loader_grammar_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${FLEX_loader_lexer_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${PROBES_OBJECT} PROPERTIES EXTERNAL_OBJECT true GENERATED true)

if(UNIX)
  set_source_files_properties(${BASE_DIR}/json_builder.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_allocator.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_path.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_types_internal.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
endif(UNIX)

SET_SOURCE_FILES_PROPERTIES(
  ${EXECUTABLES_DIR}/csql.c
  ${EXECUTABLES_DIR}/csql_session.c
  ${EXECUTABLES_DIR}/csql_result.c
  ${EXECUTABLES_DIR}/csql_support.c
  ${EXECUTABLES_DIR}/csql_result_format.c
  ${EXECUTABLES_DIR}/csql_wire.c
  ${EXECUTABLES_DIR}/util_sa.c
  ${EXECUTABLES_DIR}/util_cs.c
  ${EXECUTABLES_DIR}/checksumdb.c
  ${EXECUTABLES_DIR}/util_common.c
  ${EXECUTABLES_DIR}/compactdb.c
  ${EXECUTABLES_DIR}/compactdb_cl.c
  ${EXECUTABLES_DIR}/compactdb_common.c
  ${EXECUTABLES_DIR}/unloaddb.c
  ${EXECUTABLES_DIR}/unload_object.c
  ${EXECUTABLES_DIR}/unload_object_file.c
  ${EXECUTABLES_DIR}/unload_schema.c
  ${EXECUTABLES_DIR}/file_hash.c
  ${COMPAT_SOURCES}
  ${BASE_SOURCES}
  ${HEAPLAYER_SOURCES}
  ${CONNECTION_SOURCES}
  ${CONNECTION_TCP_SOURCE}
  ${COMMUNICATION_SOURCES}
  ${MONITOR_SOURCES}
  ${PARSER_DIR}/parser_support.c
  ${PARSER_DIR}/show_meta.c
  ${PARSER_DIR}/double_byte_support.c
  ${PARSER_DIR}/method_transform.c
  ${PARSER_DIR}/cnf.c
  ${PARSER_DIR}/compile.c
  ${PARSER_DIR}/parse_dbi.c
  ${PARSER_DIR}/parse_evaluate.c
  ${PARSER_DIR}/keyword.c
  ${PARSER_DIR}/parse_tree_cl.c
  ${PARSER_DIR}/parse_tree.c
  ${PARSER_DIR}/query_result.c
  ${PARSER_DIR}/name_resolution.c
  ${PARSER_DIR}/semantic_check.c
  ${PARSER_DIR}/type_checking.c
  ${PARSER_DIR}/xasl_generation.c
  ${PARSER_DIR}/scanner_support.c
  ${PARSER_DIR}/view_transform.c
  ${OPTIMIZER_SOURCES}
  ${REWRITER_SOURCES}
  ${QUERY_SOURCES}
  ${OBJECT_SOURCES}
  ${SP_SOURCES}
  ${PARALLEL_SCAN_SOURCES}
  ${PARALLEL_QUERY_EXECUTE_SOURCES}
  ${METHOD_SOURCES}
  ${THREAD_SOURCES}
  ${TRANSACTION_SOURCES}
  ${STORAGE_SOURCES}
  ${ES_SOURCES}
  ${SESSION_SOURCES}
  ${PROBES_OBJECT}
  ${XASL_SOURCES}
  ${LOADDB_SOURCES}
  ${HISTOGRAM_SOURCES}
  PROPERTIES LANGUAGE CXX
  )

SET_SOURCE_FILES_PROPERTIES(
  ${CSQL_GRAMMAR_OUTPUT}
  ${CSQL_LEXER_OUTPUT}
  ${COMPAT_SOURCES_C}
  PROPERTIES LANGUAGE C
  )

add_library(cubridsa SHARED
  ${EXECUTABLE_SOURCES}
  ${EXECUTABLE_HEADERS}
  ${COMPAT_SOURCES}
  ${BASE_SOURCES}
  ${BASE_HEADERS}
  ${COMMUNICATION_SOURCES}
  ${COMPAT_SOURCES}
  ${COMPAT_SOURCES_C}
  ${CONNECTION_SOURCES}
  ${CONNECTION_HEADERS}
  ${CONNECTION_TCP_SOURCE}
  ${DEBUGGING_HEADERS}
  ${ES_SOURCES}
  ${EXECUTABLE_SOURCES}
  ${HEAPLAYER_SOURCES}
  ${SP_SOURCES}
  ${SP_HEADERS}
  ${PARALLEL_SCAN_SOURCES}
  ${PARALLEL_SCAN_HEADERS}
  ${PARALLEL_QUERY_EXECUTE_SOURCES}
  ${PARALLEL_QUERY_EXECUTE_HEADERS}
  ${METHOD_SOURCES}
  ${MONITOR_HEADERS}
  ${MONITOR_SOURCES}
  ${OBJECT_HEADERS}
  ${OBJECT_SOURCES}
  ${OPTIMIZER_SOURCES}
  ${REWRITER_SOURCES}
  ${QUERY_HEADERS}
  ${QUERY_SOURCES}
  ${PARSER_HEADERS}
  ${PARSER_SOURCES}
  ${PROBES_OBJECT}
  ${THREAD_SOURCES}
  ${TRANSACTION_HEADERS}
  ${TRANSACTION_SOURCES}
  ${SESSION_SOURCES}
  ${STORAGE_HEADERS}
  ${STORAGE_SOURCES}
  ${XASL_HEADERS}
  ${XASL_SOURCES}
  ${LOADDB_SOURCES}
  ${LOADDB_HEADERS}
  ${HISTOGRAM_SOURCES}
  ${HISTOGRAM_HEADERS}
  )
set_target_properties(cubridsa PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")

target_compile_definitions(cubridsa PRIVATE SA_MODE CUBRID_EXPORTING ${COMMON_DEFS})
if(WIN32)
  set_source_files_properties(${BASE_DIR}/message_catalog.c PROPERTIES COMPILE_FLAGS -DNDEBUG)
  set_source_files_properties(${HEAPLAYERS_DIR}/customheaps.cpp PROPERTIES COMPILE_FLAGS -Od)
  SET_SOURCE_FILES_PROPERTIES(
    ${CSQL_GRAMMAR_OUTPUT}
    ${LOADER_GRAMMAR_OUTPUT}
    ${CSQL_LEXER_OUTPUT}
    ${LOADER_LEXER_OUTPUT}
    PROPERTIES COMPILE_FLAGS /WX-
  )
  set_source_files_properties(${BISON_csql_grammar_OUTPUTS} PROPERTIES COMPILE_FLAGS "${COMPILE_FLAGS} -Og-")
  target_compile_definitions(cubridsa PRIVATE YY_NO_UNISTD_H)
  target_link_libraries(cubridsa LINK_PRIVATE ws2_32)
  set_target_properties(cubridsa PROPERTIES LINK_FLAGS "/DEF:\"${CMAKE_SOURCE_DIR}/win/cubridsa/cubridsa.def\"" LINK_FLAGS_RELEASE "/NODEFAULTLIB:libcmt.lib" LINK_FLAGS_DEBUG "/NODEFAULTLIB:msvcrt.lib")
endif(WIN32)

# include target_external_dependencies function
include(expand_dependency)

target_include_directories(cubridsa
  PRIVATE
    ${FLEX_INCLUDE_DIRS}
    ${EP_INCLUDES}
  )

target_link_libraries(cubridsa
  PRIVATE
    ${EP_LIBS}
  PUBLIC
    ${CMAKE_DL_LIBS}
    stdc++fs
    rt
    cascci
  )

if(UNIX)
  target_include_directories(cubridsa PUBLIC ${TBB_INCLUDES})
  target_link_libraries(cubridsa PRIVATE ${TBB_LIBS})
  target_link_options(cubridsa PRIVATE "LINKER:--exclude-libs,libssl.a:libcrypto.a")
  add_dependencies(cubridsa ${TBB_TARGETS})
endif(UNIX)

add_dependencies(cubridsa
  gen_csql_grammar
  gen_csql_lexer
  gen_loader_grammar
  gen_loader_lexer
  ${EP_TARGETS}
  )

if(ENABLE_SYSTEMTAP)
  target_include_directories(cubridsa PRIVATE ${CMAKE_BINARY_DIR})
  add_dependencies(cubridsa gen_probes)
endif(ENABLE_SYSTEMTAP)

install(TARGETS cubridsa
  RUNTIME DESTINATION ${CUBRID_BINDIR} COMPONENT Library
  LIBRARY DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
  )

# The CDC API (cubrid_log.h): its own library, whose session rides libcubridsa's thin-client wire (csql_wire.c)
add_library(cubridcdc SHARED ${API_DIR}/cubrid_log.c)
set_source_files_properties(${API_DIR}/cubrid_log.c PROPERTIES LANGUAGE CXX)
set_target_properties(cubridcdc PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")
target_compile_definitions(cubridcdc PRIVATE SA_MODE ${COMMON_DEFS})
target_include_directories(cubridcdc PRIVATE ${FLEX_INCLUDE_DIRS} ${EP_INCLUDES})
target_link_libraries(cubridcdc PRIVATE cubridsa)
add_dependencies(cubridcdc cubridsa)
install(TARGETS cubridcdc
  LIBRARY DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
  )

# install pdb files for debugging on windows
if(WIN32)
  install(DIRECTORY
    ${CMAKE_CURRENT_BINARY_DIR}/\${CMAKE_INSTALL_CONFIG_NAME}/
    DESTINATION ${CUBRID_BINDIR} COMPONENT Debuginfo
    FILES_MATCHING PATTERN "*.pdb"
    )
endif(WIN32)

# lea_heap.c includes the unmodified 3rd party dlmalloc (malloc_2_8_3.c), which uses
# the GNU null pointer arithmetic extension. Do not edit that file; silence the
# diagnostic for this one translation unit instead.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set_source_files_properties(${HEAPLAYERS_DIR}/lea_heap.c PROPERTIES COMPILE_OPTIONS "-Wno-gnu-null-pointer-arithmetic")
endif()

# The Bison generated load_grammar.hpp declares a copy assignment operator for
# stack_symbol_type without the matching copy constructor. Generated file, so
# suppress the diagnostic for the units that include it rather than patching it.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set_source_files_properties(
    ${LOADER_GRAMMAR_OUTPUT}
    ${LOADER_LEXER_OUTPUT}
    PROPERTIES COMPILE_OPTIONS "-Wno-deprecated-copy-with-user-provided-copy"
  )
endif()
