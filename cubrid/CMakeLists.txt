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

set(COMPAT_SOURCES
  ${COMPAT_DIR}/cnv.c
  ${COMPAT_DIR}/db_date.c
  ${COMPAT_DIR}/db_elo.c
  ${COMPAT_DIR}/db_function.cpp
  ${COMPAT_DIR}/db_json.cpp
  ${COMPAT_DIR}/db_json_allocator.cpp
  ${COMPAT_DIR}/db_json_path.cpp
  ${COMPAT_DIR}/db_json_types_internal.cpp
  ${COMPAT_DIR}/db_macro.c
  ${COMPAT_DIR}/db_set.c
  ${COMPAT_DIR}/db_value_printer.cpp
  )
set (COMPAT_HEADERS
  ${COMPAT_DIR}/dbtype_def.h
  ${COMPAT_DIR}/db_function.hpp
  ${COMPAT_DIR}/db_json.hpp
  ${COMPAT_DIR}/db_json_allocator.hpp
  ${COMPAT_DIR}/db_json_path.hpp
  ${COMPAT_DIR}/db_json_types_internal.hpp
  ${COMPAT_DIR}/db_set.h
  ${COMPAT_DIR}/db_set_function.h
  ${COMPAT_DIR}/dbtype_function.i
  )

set(THREAD_SOURCES
  ${THREAD_DIR}/concurrency_slot.cpp
  ${THREAD_DIR}/critical_section.c
  ${THREAD_DIR}/critical_section_tracker.cpp
  ${THREAD_DIR}/thread_daemon.cpp
  ${THREAD_DIR}/thread_entry.cpp
  ${THREAD_DIR}/thread_entry_task.cpp
  ${THREAD_DIR}/thread_lockfree_hash_map.cpp
  ${THREAD_DIR}/thread_looper.cpp
  ${THREAD_DIR}/thread_manager.cpp
  ${THREAD_DIR}/thread_waiter.cpp
  ${THREAD_DIR}/thread_worker_pool_impl.cpp
  ${THREAD_DIR}/thread_worker_pool_taskcap.cpp
  )
set(THREAD_HEADERS
  ${THREAD_DIR}/concurrency_slot.hpp
  ${THREAD_DIR}/critical_section_tracker.hpp
  ${THREAD_DIR}/thread_compat.hpp
  ${THREAD_DIR}/thread_daemon.hpp
  ${THREAD_DIR}/thread_entry.hpp
  ${THREAD_DIR}/thread_entry_task.hpp
  ${THREAD_DIR}/thread_lockfree_hash_map.hpp
  ${THREAD_DIR}/thread_looper.hpp
  ${THREAD_DIR}/thread_manager.hpp
  ${THREAD_DIR}/thread_task.hpp
  ${THREAD_DIR}/thread_waiter.hpp
  ${THREAD_DIR}/thread_worker_pool.hpp
  ${THREAD_DIR}/thread_worker_pool_impl.hpp
  ${THREAD_DIR}/thread_worker_pool_elastic.hpp
  ${THREAD_DIR}/thread_worker_pool_taskcap.hpp
  )

set(BASE_SOURCES
  ${BASE_DIR}/area_alloc.c
  ${BASE_DIR}/base64.c
  ${BASE_DIR}/binaryheap.c
  ${BASE_DIR}/bit.c
  ${BASE_DIR}/chartype.c
  ${BASE_DIR}/databases_file.c
  ${BASE_DIR}/dtoa.c
  ${BASE_DIR}/dynamic_array.c
  ${BASE_DIR}/encryption.c
  ${BASE_DIR}/environment_variable.c
  ${BASE_DIR}/error_context.cpp
  ${BASE_DIR}/error_manager.c
  ${BASE_DIR}/trace_event_log.c
  ${BASE_DIR}/fault_injection.c
  ${BASE_DIR}/fileline_location.cpp
  ${BASE_DIR}/filesys_temp.cpp
  ${BASE_DIR}/fixed_alloc.c
  ${BASE_DIR}/ini_parser.c
  ${BASE_DIR}/intl_support.c
  ${BASE_DIR}/json_builder.cpp
  ${BASE_DIR}/language_support.c
  ${BASE_DIR}/locale_helper.cpp
  ${BASE_DIR}/locale_support.c
  ${BASE_DIR}/lock_free.c
  ${BASE_DIR}/lockfree_bitmap.cpp
  ${BASE_DIR}/lockfree_hashmap.cpp
  ${BASE_DIR}/lockfree_transaction_descriptor.cpp
  ${BASE_DIR}/lockfree_transaction_table.cpp
  ${BASE_DIR}/lockfree_transaction_system.cpp
  ${BASE_DIR}/mem_block.cpp
  ${BASE_DIR}/memory_alloc.c
  ${BASE_DIR}/memory_hash.c
  ${BASE_DIR}/memory_monitor_api.cpp
  ${BASE_DIR}/memory_monitor_sr.cpp
  ${BASE_DIR}/memory_monitor_cl.cpp
  ${BASE_DIR}/memory_wrapper.cpp
  ${BASE_DIR}/memory_private_allocator.cpp
  ${BASE_DIR}/message_catalog.c
  ${BASE_DIR}/misc_string.c
  ${BASE_DIR}/mprec.c
  ${BASE_DIR}/object_representation_sr.c
  ${BASE_DIR}/packer.cpp
  ${BASE_DIR}/get_clock_freq.c
  ${BASE_DIR}/perf.cpp
  ${BASE_DIR}/pinnable_buffer.cpp
  ${BASE_DIR}/pinning.cpp
  ${BASE_DIR}/perf_monitor.c
  ${BASE_DIR}/perf_monitor_trackers.cpp
  ${BASE_DIR}/porting.c
  ${BASE_DIR}/printer.cpp
  ${BASE_DIR}/process_util.c
  ${BASE_DIR}/release_string.c
  ${BASE_DIR}/resource_tracker.cpp
  ${BASE_DIR}/sha1.c
  ${BASE_DIR}/stack_dump.c
  ${BASE_DIR}/string_buffer.cpp
  ${BASE_DIR}/system_parameter.c
  ${BASE_DIR}/tsc_timer.c
  ${BASE_DIR}/tz_support.c
  ${BASE_DIR}/uca_support.c
  ${BASE_DIR}/unicode_support.c
  ${BASE_DIR}/util_func.c
  ${BASE_DIR}/xml_parser.c
  ${BASE_DIR}/packet_buffer.cpp
  ${BASE_DIR}/DMRBMemoryPool.cpp
  ${BASE_DIR}/ifsys.cpp
  ${BASE_DIR}/nonblocking.cpp
  ${BASE_DIR}/epoll.cpp
  ${BASE_DIR}/filesys_parser.cpp
  ${BASE_DIR}/cgroup.cpp
  ${BASE_DIR}/resources.cpp
  )
set (BASE_HEADERS
  ${BASE_DIR}/compressor.hpp
  ${BASE_DIR}/error_code.h
  ${BASE_DIR}/error_context.hpp
  ${BASE_DIR}/error_manager.h
  ${BASE_DIR}/extensible_array.hpp
  ${BASE_DIR}/fileline_location.hpp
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
  ${BASE_DIR}/memory_cwrapper.h
  ${BASE_DIR}/memory_wrapper.hpp
  ${BASE_DIR}/memory_monitor_common.hpp
  ${BASE_DIR}/memory_monitor_sr.hpp
  ${BASE_DIR}/memory_reference_store.hpp
  ${BASE_DIR}/memory_private_allocator.hpp
  ${BASE_DIR}/msgcat_set_log.hpp
  ${BASE_DIR}/packable_object.hpp
  ${BASE_DIR}/packer.hpp
  ${BASE_DIR}/perf.hpp
  ${BASE_DIR}/perf_def.hpp
  ${BASE_DIR}/perf_monitor.h
  ${BASE_DIR}/perf_monitor_trackers.hpp
  ${BASE_DIR}/pinning.hpp
  ${BASE_DIR}/pinnable_buffer.hpp
  ${BASE_DIR}/porting_inline.hpp
  ${BASE_DIR}/process_util.h
  ${BASE_DIR}/resource_tracker.hpp
  ${BASE_DIR}/scope_exit.hpp
  ${BASE_DIR}/string_buffer.hpp
  ${BASE_DIR}/fixed_size_allocator.hpp
  ${BASE_DIR}/span.hpp
  ${BASE_DIR}/byte_span_writer.hpp
  ${BASE_DIR}/ifsys.hpp
  ${BASE_DIR}/packet_buffer.hpp
  ${BASE_DIR}/DMRB.hpp
  ${BASE_DIR}/DMRBMemoryPool.hpp
  ${BASE_DIR}/nonblocking.hpp
  ${BASE_DIR}/epoll.hpp
  ${BASE_DIR}/filesys_parser.hpp
  ${BASE_DIR}/cgroup.hpp
  ${BASE_DIR}/resources.hpp
  ${BASE_DIR}/count_registry.hpp
  )

# the utilities a thin command tool asks the server to run
set(EXECUTABLE_SOURCES
  ${EXECUTABLES_DIR}/checksumdb.c
  ${EXECUTABLES_DIR}/compactdb_cl.c
  ${EXECUTABLES_DIR}/compactdb_common.c
  ${EXECUTABLES_DIR}/extract_schema.cpp
  ${EXECUTABLES_DIR}/file_hash.c
  ${EXECUTABLES_DIR}/unload_object.c
  ${EXECUTABLES_DIR}/unload_object_file.c
  ${EXECUTABLES_DIR}/unload_schema.c
  ${EXECUTABLES_DIR}/unloaddb.c
  ${EXECUTABLES_DIR}/util_common.c
  ${EXECUTABLES_DIR}/util_cs.c
  )

set(HEAPLAYER_SOURCES
  ${HEAPLAYERS_DIR}/customheaps.cpp
  ${HEAPLAYERS_DIR}/lea_heap.c
  )

set(CONNECTION_SOURCES
  ${CONNECTION_DIR}/connection_sr.c
  ${CONNECTION_DIR}/connection_list_sr.c
  ${CONNECTION_DIR}/connection_globals.c
  ${CONNECTION_DIR}/server_support.c
  ${CONNECTION_DIR}/connection_support.cpp
  ${CONNECTION_DIR}/host_lookup.c
  ${CONNECTION_DIR}/connection_context.cpp
  ${CONNECTION_DIR}/master_connector.cpp
  ${CONNECTION_DIR}/adoption.cpp
  ${CONNECTION_DIR}/driver_session.cpp
  ${CONNECTION_DIR}/connection_pool.cpp
  ${CONNECTION_DIR}/connection_worker.cpp
  ${CONNECTION_DIR}/coordinator.cpp
  ${CONNECTION_DIR}/placement.cpp
  ${CONNECTION_DIR}/receiver.cpp
  ${CONNECTION_DIR}/transmitter.cpp
  ${CONNECTION_DIR}/buffer.cpp
  )

set(CONNECTION_HEADERS
  ${CONNECTION_DIR}/connection_support.hpp
  ${CONNECTION_DIR}/connection_context.hpp
  ${CONNECTION_DIR}/master_connector.hpp
  ${CONNECTION_DIR}/adoption.hpp
  ${CONNECTION_DIR}/driver_session.hpp
  ${CONNECTION_DIR}/connection_pool.hpp
  ${CONNECTION_DIR}/connection_worker.hpp
  ${CONNECTION_DIR}/coordinator.hpp
  ${CONNECTION_DIR}/placement.hpp
  ${CONNECTION_DIR}/connection_statistics.hpp
  ${CONNECTION_DIR}/receiver.hpp
  ${CONNECTION_DIR}/transmitter.hpp
  ${CONNECTION_DIR}/buffer.hpp
  )

set(COMMUNICATION_SOURCES
  ${COMMUNICATION_DIR}/network_common.cpp
  ${COMMUNICATION_DIR}/network_callback_sr.cpp
  ${COMMUNICATION_DIR}/network_interface_sr.cpp
  ${COMMUNICATION_DIR}/network_sr.c
  ${COMMUNICATION_DIR}/stream_session.cpp
  ${COMMUNICATION_DIR}/stream_handle.cpp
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
  ${MONITOR_DIR}/monitor_vacuum_ovfp_threshold.cpp
)

set(MONITOR_HEADERS
  ${MONITOR_DIR}/monitor_collect.hpp
  ${MONITOR_DIR}/monitor_definition.hpp
  ${MONITOR_DIR}/monitor_registration.hpp
  ${MONITOR_DIR}/monitor_statistic.hpp
  ${MONITOR_DIR}/monitor_transaction.hpp
  ${MONITOR_DIR}/monitor_vacuum_ovfp_threshold.hpp
)

set(QUERY_SOURCES
  ${QUERY_DIR}/arithmetic.c
  ${QUERY_DIR}/crypt_opfunc.c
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
  ${OBJECT_DIR}/elo.c
  ${OBJECT_DIR}/identifier_store.cpp
  ${OBJECT_DIR}/lob_locator.cpp
  ${OBJECT_DIR}/object_domain.c
  ${OBJECT_DIR}/object_domain_convert.cpp
  ${OBJECT_DIR}/object_primitive.c
  ${OBJECT_DIR}/object_representation.c
  ${BASE_DIR}/replication_key.c
  ${OBJECT_DIR}/set_object.c
  ${OBJECT_DIR}/schema_information_schema.cpp
  ${OBJECT_DIR}/schema_system_catalog.cpp
  ${OBJECT_DIR}/transform.c
  )
set(OBJECT_HEADERS
  ${OBJECT_DIR}/lob_locator.hpp
)

set(SP_SOURCES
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
  ${SP_DIR}/sp_code.cpp
  )

set(SP_HEADERS
  ${SP_DIR}/pl_connection.hpp
  ${SP_DIR}/pl_execution_stack_context.hpp
  ${SP_DIR}/pl_signature.hpp
  ${SP_DIR}/pl_struct_compile.cpp
)

set(PARALLEL_MERGE_JOIN_SOURCES
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join_partition.cpp
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join_task.cpp
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join.cpp
)

set(PARALLEL_MERGE_JOIN_HEADERS
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join_partition.hpp
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join_task.hpp
  ${PARALLEL_MERGE_JOIN_DIR}/px_merge_join.hpp
)

set(PARALLEL_SCAN_SOURCES
  ${PARALLEL_SCAN_DIR}/px_scan_instnum.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_heap.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_list.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_index.cpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_key_range_list.cpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_leaf_page_dispatcher.cpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_overflow_chain_pool.cpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_overflow_drain_fsm.cpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_leaf_slot_walker.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator_list.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator_index.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_result_handler.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_pre_execution_info.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_task.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_trace_handler.cpp
  ${PARALLEL_SCAN_DIR}/px_scan.cpp
  )

set(PARALLEL_SCAN_HEADERS
  ${PARALLEL_SCAN_DIR}/px_scan_instnum.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_heap.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_list.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_input_handler_index.hpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_key_range_list.hpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_leaf_page_dispatcher.hpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_overflow_chain_pool.hpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_overflow_drain_fsm.hpp
  ${PARALLEL_SCAN_DIR}/index/px_scan_index_leaf_slot_walker.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_result_handler.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_result_type.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator_list.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_slot_iterator_index.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_pre_execution_info.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_task.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_trace_handler.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_type.hpp
  ${PARALLEL_SCAN_DIR}/px_scan_type_enum.hpp
  ${PARALLEL_SCAN_DIR}/px_scan.hpp
  )

set(PARALLEL_QUERY_SOURCES
  ${PARALLEL_QUERY_DIR}/px_worker_manager_global.cpp
  ${PARALLEL_QUERY_DIR}/px_worker_manager.cpp
  ${PARALLEL_QUERY_DIR}/px_callable_task.cpp
  ${PARALLEL_QUERY_DIR}/px_sort.c
  ${PARALLEL_QUERY_DIR}/px_thread_safe_queue.cpp
  ${PARALLEL_QUERY_DIR}/px_task_manager.cpp
  ${PARALLEL_QUERY_DIR}/px_parallel.cpp
  )

set(PARALLEL_QUERY_HEADERS
  ${PARALLEL_QUERY_DIR}/px_worker_manager_global.hpp
  ${PARALLEL_QUERY_DIR}/px_worker_manager.hpp
  ${PARALLEL_QUERY_DIR}/px_callable_task.hpp
  ${PARALLEL_QUERY_DIR}/px_sort.h
  ${PARALLEL_QUERY_DIR}/px_thread_safe_queue.hpp
  ${PARALLEL_QUERY_DIR}/px_task_manager.hpp
  ${PARALLEL_QUERY_DIR}/px_interrupt.hpp
  ${PARALLEL_QUERY_DIR}/px_parallel.hpp
  )

set(PARALLEL_QUERY_EXECUTE_SOURCES
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_executor.cpp
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_task.cpp
  )
set(PARALLEL_QUERY_EXECUTE_HEADERS
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_executor.hpp
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_task.hpp
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_job.hpp
  )

set(METHOD_SOURCES
  ${METHOD_DIR}/method_error.cpp
  ${METHOD_DIR}/method_query_util.cpp
  ${METHOD_DIR}/method_struct_invoke.cpp
  ${METHOD_DIR}/method_struct_value.cpp
  ${METHOD_DIR}/method_struct_oid_info.cpp
  ${METHOD_DIR}/method_struct_query.cpp
  ${METHOD_DIR}/method_struct_schema_info.cpp
  ${METHOD_DIR}/method_struct_parameter_info.cpp
  ${METHOD_DIR}/method_scan.cpp
  ${METHOD_DIR}/query_method.cpp
  )

set(TRANSACTION_SOURCES
  ${TRANSACTION_DIR}/boot_sr.c
  ${TRANSACTION_DIR}/client_credentials.cpp
  ${TRANSACTION_DIR}/locator.c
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
  ${TRANSACTION_DIR}/log_recovery_redo_parallel.cpp
  ${TRANSACTION_DIR}/log_system_tran.cpp
  ${TRANSACTION_DIR}/log_tran_table.c
  ${TRANSACTION_DIR}/log_applier.c
  ${TRANSACTION_DIR}/log_applier_sql_log.c
  ${APPLIER_DIR}/log_applier_coordinator.cpp
  ${APPLIER_DIR}/log_applier_task_queue.cpp
  ${APPLIER_DIR}/log_applier_result_queue.cpp
  ${APPLIER_DIR}/log_applier_inflight.cpp
  ${APPLIER_DIR}/log_applier_gate.cpp
  ${APPLIER_DIR}/log_applier_pending.cpp
  ${APPLIER_DIR}/log_applier_worker.cpp
  ${APPLIER_DIR}/log_applier_worker_context.cpp
  ${APPLIER_DIR}/log_applier_wset_label.cpp
  ${APPLIER_DIR}/log_applier_stat.cpp
  ${APPLIER_DIR}/log_applier_stat_store.cpp
  ${APPLIER_DIR}/log_applier_stat_print.cpp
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
  ${TRANSACTION_DIR}/recovery.c
  ${TRANSACTION_DIR}/replication.c
  ${TRANSACTION_DIR}/transaction_sr.c
  ${TRANSACTION_DIR}/transaction_exec_token.cpp
  ${TRANSACTION_DIR}/transaction_transient.cpp
  ${TRANSACTION_DIR}/wait_for_graph.c
  ${TRANSACTION_DIR}/flashback.c
  ${TRANSACTION_DIR}/flashback_cl.c
  )
set(TRANSACTION_HEADERS
  ${TRANSACTION_DIR}/client_credentials.hpp
  ${TRANSACTION_DIR}/lock_deferred_wake.hpp
  ${TRANSACTION_DIR}/lock_group.hpp
  ${TRANSACTION_DIR}/log_2pc.h
  ${TRANSACTION_DIR}/log_append.hpp
  ${TRANSACTION_DIR}/log_archives.hpp
  ${TRANSACTION_DIR}/log_commit_batch.hpp
  ${TRANSACTION_DIR}/log_commit_batch_policy.hpp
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
  ${TRANSACTION_DIR}/flashback.h
  ${TRANSACTION_DIR}/flashback_cl.h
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
  ${STORAGE_DIR}/internal_lob_dml_executor.cpp
  ${STORAGE_DIR}/oid.c
  ${STORAGE_DIR}/oos_file.cpp
  ${STORAGE_DIR}/oos_util.cpp
  ${STORAGE_DIR}/overflow_file.c
  ${STORAGE_DIR}/page_buffer.c
  ${STORAGE_DIR}/record_descriptor.cpp
  ${STORAGE_DIR}/slotted_page.c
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
  ${STORAGE_DIR}/double_write_buffer.hpp
  ${STORAGE_DIR}/ftab_set.hpp
  ${STORAGE_DIR}/record_descriptor.hpp
  ${STORAGE_DIR}/vpid.hpp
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
  ${LOADDB_DIR}/load_internal_lob.cpp
  ${LOADDB_DIR}/load_semantic_helper.cpp
  ${LOADDB_DIR}/load_server_loader.cpp
  ${LOADDB_DIR}/load_session.cpp
  ${LOADDB_DIR}/load_worker_manager.cpp
  )

set(LOADDB_HEADERS
  ${BISON_loader_grammar_OUTPUT_HEADER}
  ${LOADDB_DIR}/load_class_registry.hpp
  ${LOADDB_DIR}/load_common.hpp
  ${LOADDB_DIR}/load_db_value_converter.hpp
  ${LOADDB_DIR}/load_driver.hpp
  ${LOADDB_DIR}/load_error_handler.hpp
  ${LOADDB_DIR}/load_internal_lob.hpp
  ${LOADDB_DIR}/load_semantic_helper.hpp
  ${LOADDB_DIR}/load_server_loader.hpp
  ${LOADDB_DIR}/load_session.hpp
  ${LOADDB_DIR}/load_worker_manager.hpp
  ${LOADDB_DIR}/internal_lob_stream_kind.h
  )

list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/heartbeat.c)
if(UNIX)
  list(APPEND BASE_SOURCES ${BASE_DIR}/cubrid_getopt_long.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/variable_string.c)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/tcp.c)
  list(APPEND STORAGE_SOURCES ${STORAGE_DIR}/es_owfs.c)
  list(APPEND TRANSACTION_SOURCES ${TRANSACTION_DIR}/log_commit_batch.cpp)
else(UNIX)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/wintcp.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/cubrid_getopt_long.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/rand.c)
endif(UNIX)

set_source_files_properties(${PROBES_OBJECT} PROPERTIES EXTERNAL_OBJECT true GENERATED true)
set_source_files_properties(${BISON_loader_grammar_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${FLEX_loader_lexer_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${BISON_csql_grammar_OUTPUTS} PROPERTIES GENERATED true)
set_source_files_properties(${FLEX_csql_lexer_OUTPUTS} PROPERTIES GENERATED true)

# the client half (parser/optimizer/schema/workspace) compiled into the server library
# under SERVER_MODE, so a server thread can compile SQL in-process.
# File list mirrors sa/CMakeLists.txt minus standalone-utility and network-transport files.
set(CLIENT_HALF_SOURCES
  ${BASE_DIR}/ddl_log.c
  ${BASE_DIR}/dynamic_load.c
  ${BASE_DIR}/hide_password.cpp
  ${COMMUNICATION_DIR}/network_callback_cl.cpp
  ${COMMUNICATION_DIR}/network_histogram.cpp
  ${COMMUNICATION_DIR}/network_interface_cl.c
  ${COMMUNICATION_DIR}/stream_client.c
  ${COMPAT_DIR}/db_admin.c
  ${COMPAT_DIR}/db_class.c
  ${COMPAT_DIR}/db_info.c
  ${COMPAT_DIR}/db_method_static.cpp
  ${COMPAT_DIR}/db_obj.c
  ${COMPAT_DIR}/db_old.c
  ${COMPAT_DIR}/db_query.c
  ${COMPAT_DIR}/db_temp.c
  ${COMPAT_DIR}/db_vdb.c
  ${COMPAT_DIR}/db_stmt_cache.cpp
  ${COMPAT_DIR}/db_virt.c
  ${COMPAT_DIR}/dbtype_function.c
  ${METHOD_DIR}/method_callback.cpp
  ${METHOD_DIR}/method_oid_handler.cpp
  ${METHOD_DIR}/method_query_handler.cpp
  ${OBJECT_DIR}/authenticate.c
  ${OBJECT_DIR}/authenticate_access_auth.cpp
  ${OBJECT_DIR}/authenticate_access_class.cpp
  ${OBJECT_DIR}/authenticate_access_user.cpp
  ${OBJECT_DIR}/authenticate_cache.cpp
  ${OBJECT_DIR}/authenticate_context.cpp
  ${OBJECT_DIR}/authenticate_grant.cpp
  ${OBJECT_DIR}/authenticate_migration.cpp
  ${OBJECT_DIR}/authenticate_owner.cpp
  ${OBJECT_DIR}/authenticate_password.cpp
  ${OBJECT_DIR}/class_description.cpp
  ${OBJECT_DIR}/class_object.c
  ${OBJECT_DIR}/client_session_context.cpp
  ${OBJECT_DIR}/object_accessor.c
  ${OBJECT_DIR}/object_description.cpp
  ${OBJECT_DIR}/object_print.c
  ${OBJECT_DIR}/object_print_util.cpp
  ${OBJECT_DIR}/object_printer.cpp
  ${OBJECT_DIR}/object_template.c
  ${OBJECT_DIR}/quick_fit.c
  ${OBJECT_DIR}/schema_class_truncator.cpp
  ${OBJECT_DIR}/schema_information_schema_install.cpp
  ${OBJECT_DIR}/schema_information_schema_install_query_spec.cpp
  ${OBJECT_DIR}/schema_manager.c
  ${OBJECT_DIR}/schema_system_catalog_install.cpp
  ${OBJECT_DIR}/schema_system_catalog_install_query_spec.cpp
  ${OBJECT_DIR}/schema_system_metadata_builder.cpp
  ${OBJECT_DIR}/schema_system_metadata_definition.cpp
  ${OBJECT_DIR}/schema_template.c
  ${OBJECT_DIR}/sensitivity_label.cpp
  ${OBJECT_DIR}/transform_cl.c
  ${OBJECT_DIR}/trigger_description.cpp
  ${OBJECT_DIR}/trigger_manager.c
  ${OBJECT_DIR}/virtual_object.c
  ${OBJECT_DIR}/work_space.c
  ${OPTIMIZER_DIR}/plan_generation.c
  ${OPTIMIZER_DIR}/query_bitset.c
  ${OPTIMIZER_DIR}/query_graph.c
  ${OPTIMIZER_DIR}/query_planner.c
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_cl.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/row_snapshot_cl.cpp
  ${PARALLEL_QUERY_EXECUTE_DIR}/px_query_checker.cpp
  ${PARALLEL_SCAN_DIR}/px_scan_checker.cpp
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
  ${PARSER_DIR}/xasl_generation.c
  ${PARSER_DIR}/xasl_regu_alloc.cpp
  ${QUERY_DIR}/cursor.c
  ${QUERY_DIR}/execute_schema.c
  ${QUERY_DIR}/execute_statement.c
  ${QUERY_DIR}/query_cl.c
  ${QUERY_DIR}/xasl_to_stream.c
  ${REWRITER_DIR}/query_rewrite.c
  ${REWRITER_DIR}/query_rewrite_auto_parameterize.c
  ${REWRITER_DIR}/query_rewrite_select.c
  ${REWRITER_DIR}/query_rewrite_set.c
  ${REWRITER_DIR}/query_rewrite_subquery.c
  ${REWRITER_DIR}/query_rewrite_term.c
  ${SP_DIR}/jsp_cl.cpp
  ${SP_DIR}/sp_catalog.cpp
  ${SP_DIR}/sp_context_rules.cpp
  ${STORAGE_DIR}/statistics_cl.c
  ${TRANSACTION_DIR}/boot_cl.c
  ${TRANSACTION_DIR}/locator_cl.c
  ${TRANSACTION_DIR}/transaction_cl.c
  )

if(UNIX)
  set_source_files_properties(${BASE_DIR}/json_builder.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_allocator.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_path.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
  set_source_files_properties(${COMPAT_DIR}/db_json_types_internal.cpp PROPERTIES COMPILE_FLAGS -Wno-unknown-pragmas)
endif(UNIX)

# stage B1 (#117): the CAS speaker folded into the server so an adopted
# driver connection's session thread can run the CAS request loop in-process
# (driver_session.cpp).  The per-CAS-process globals in these files are
# thread-local under SERVER_MODE (CAS_TLS, cas_common_vars.h); shm reads are
# served by the stub in cas_server_support.cpp.  cas_sql_log2.c writes a
# session's SQL_LOG2 file through the client half's stdout, not through fd 1.
# cas_ssl.c ends TLS for the driver sessions; OpenSSL comes with EP_LIBS.  broker_acl.c checks a session's client
# against the ACCESS_CONTROL table in its broker's shared memory.
set(CAS_SPEAKER_SOURCES
  ${BROKER_DIR}/cas_dispatch.c
  ${BROKER_DIR}/cas_conn_helpers.c
  ${BROKER_DIR}/cas_function.c
  ${BROKER_DIR}/cas_execute.c
  ${BROKER_DIR}/cas_common_execute.c
  ${BROKER_DIR}/cas_common_function.c
  ${BROKER_DIR}/cas_common_vars.c
  ${BROKER_DIR}/cas_net_buf.c
  ${BROKER_DIR}/cas_network.c
  ${BROKER_DIR}/cas_handle.c
  ${BROKER_DIR}/cas_error.c
  ${BROKER_DIR}/cas_util.c
  ${BROKER_DIR}/cas_str_like.c
  ${BROKER_DIR}/cas_schema_info.c
  ${BROKER_DIR}/cas_meta.c
  ${BROKER_DIR}/cas_optimization.c
  ${BROKER_DIR}/cas_xa.c
  ${BROKER_DIR}/cas_log.c
  ${BROKER_DIR}/cas_sql_log2.c
  ${BROKER_DIR}/cas_ssl.c
  ${BROKER_DIR}/query_replace.c
  ${BROKER_DIR}/cas_server_support.cpp
  ${BROKER_DIR}/cas_csql.cpp
  ${BROKER_DIR}/broker_filename.c
  ${BROKER_DIR}/broker_util.c
  ${BROKER_DIR}/broker_acl.c
  )

# The csql body is folded in so CAS_FC_CSQL_REQUEST can render results
# server-side for thin csql. Mutable file-scope state in these files is
# thread-local under SERVER_MODE (CSQL_BODY_TLS, csql.h).
set(CSQL_BODY_SOURCES
  ${EXECUTABLES_DIR}/csql.c
  ${EXECUTABLES_DIR}/csql_session.c
  ${EXECUTABLES_DIR}/csql_result.c
  ${EXECUTABLES_DIR}/csql_result_format.c
  ${EXECUTABLES_DIR}/csql_support.c
  )
# ASYNC_MODE is load-bearing: without it cas_network.c loses every poll()
# timeout; CAS_CUBRID selects the CUBRID branches in cas_net_buf.c
SET_SOURCE_FILES_PROPERTIES(
  ${CAS_SPEAKER_SOURCES}
  PROPERTIES COMPILE_DEFINITIONS "ASYNC_MODE;CAS_CUBRID"
  )

SET_SOURCE_FILES_PROPERTIES(
  ${CSQL_BODY_SOURCES}
  PROPERTIES LANGUAGE CXX
  )

SET_SOURCE_FILES_PROPERTIES(
  ${BASE_SOURCES}
  ${COMMUNICATION_SOURCES}
  ${COMPAT_SOURCES}
  ${CONNECTION_SOURCES}
  ${CONNECTION_TCP_SOURCE}
  ${ES_SOURCES}
  ${EXECUTABLE_SOURCES}
  ${HEAPLAYER_SOURCES}
  ${SP_SOURCES}
  ${METHOD_SOURCES}
  ${LOADDB_SOURCES}
  ${MONITOR_SOURCES}
  ${OBJECT_SOURCES}
  ${PARSER_SOURCES}
  ${PROBES_OBJECT}
  ${QUERY_SOURCES}
  ${SESSION_SOURCES}
  ${STORAGE_SOURCES}
  ${THREAD_SOURCES}
  ${TRANSACTION_SOURCES}
  ${XASL_SOURCES}
  ${PARALLEL_QUERY_SOURCES}
  ${CLIENT_HALF_SOURCES}
  ${CAS_SPEAKER_SOURCES}
  PROPERTIES LANGUAGE CXX
  )

# grammar/lexer output must build as C++ here: under SERVER_MODE their include
# chain reaches C++-only headers (thread_compat.hpp -> <thread>).  The generated
# C code needs -fpermissive for C-style int<->enum and void* conversions, and
# -Wno-error so the Release -Werror does not re-escalate what -fpermissive
# demoted.
SET_SOURCE_FILES_PROPERTIES(
  ${BISON_csql_grammar_OUTPUTS}
  ${FLEX_csql_lexer_OUTPUTS}
  PROPERTIES LANGUAGE CXX COMPILE_FLAGS "-fpermissive -Wno-narrowing -Wno-write-strings -Wno-error"
  )

# under SERVER_MODE inlining, gcc's -Wclobbered flags allocator locals inlined
# into qo_optimize_query's setjmp frame although they are dead at the longjmp;
# keep the warning visible but not fatal
SET_SOURCE_FILES_PROPERTIES(
  ${OPTIMIZER_DIR}/query_graph.c
  PROPERTIES COMPILE_FLAGS "-Wno-error=clobbered"
  )

set (CUBRID_LIB_SOURCES
  ${BASE_SOURCES}
  ${COMMUNICATION_SOURCES}
  ${COMPAT_SOURCES}
  ${CONNECTION_SOURCES}
  ${CONNECTION_TCP_SOURCE}
  ${ES_SOURCES}
  ${EXECUTABLE_SOURCES}
  ${HEAPLAYER_SOURCES}
  ${SP_SOURCES}
  ${METHOD_SOURCES}
  ${LOADDB_SOURCES}
  ${MONITOR_SOURCES}
  ${OBJECT_SOURCES}
  ${PROBES_OBJECT}
  ${QUERY_SOURCES}
  ${SESSION_SOURCES}
  ${STORAGE_SOURCES}
  ${THREAD_SOURCES}
  ${TRANSACTION_SOURCES}
  ${XASL_SOURCES}
  ${PARALLEL_MERGE_JOIN_SOURCES}
  ${PARALLEL_SCAN_SOURCES}
  ${PARALLEL_QUERY_SOURCES}
  ${PARALLEL_QUERY_EXECUTE_SOURCES}
  ${CLIENT_HALF_SOURCES}
  ${BISON_csql_grammar_OUTPUTS}
  ${FLEX_csql_lexer_OUTPUTS}
  )

list(APPEND CUBRID_LIB_SOURCES
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_builder.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_reader.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_sampler_sr.cpp
  )

list(APPEND CUBRID_LIB_SOURCES ${CAS_SPEAKER_SOURCES})
list(APPEND CUBRID_LIB_SOURCES ${CSQL_BODY_SOURCES})

set (CUBRID_LIB_HEADERS
  ${BASE_HEADERS}
  ${COMPAT_HEADERS}
  ${DEBUGGING_HEADERS}
  ${MONITOR_HEADERS}
  ${OBJECT_HEADERS}
  ${QUERY_HEADERS}
  ${STORAGE_HEADERS}
  ${SP_HEADERS}
  ${CONNECTION_HEADERS}
  ${THREAD_HEADERS}
  ${TRANSACTION_HEADERS}
  ${XASL_HEADERS}
  ${LOADDB_HEADERS}
  ${PARALLEL_MERGE_JOIN_HEADERS}
  ${PARALLEL_SCAN_HEADERS}
  ${PARALLEL_QUERY_HEADERS}
  ${PARALLEL_QUERY_EXECUTE_HEADERS}
  )

add_library(cubrid SHARED
  ${CUBRID_LIB_SOURCES}
  ${CUBRID_LIB_HEADERS}
  )
set_target_properties(cubrid PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")
if(WIN32)
  # change library file name to libcubrid
  set_target_properties(cubrid PROPERTIES OUTPUT_NAME libcubrid)
endif(WIN32)

target_compile_definitions(cubrid PRIVATE SERVER_MODE EnableThreadMonitoring CUBRID_EXPORTING ${COMMON_DEFS})
if(WIN32)
  set_source_files_properties(${HEAPLAYERS_DIR}/customheaps.cpp PROPERTIES COMPILE_FLAGS -Od)
  set_source_files_properties(
    ${LOADER_GRAMMAR_OUTPUT}
    ${LOADER_LEXER_OUTPUT}
    PROPERTIES COMPILE_FLAGS /WX-
  )
  target_link_libraries(cubrid LINK_PRIVATE ws2_32)
  set_target_properties(cubrid PROPERTIES LINK_FLAGS "/DEF:\"${CMAKE_SOURCE_DIR}/win/libcubrid/libcubrid.def\"" LINK_FLAGS_RELEASE "/NODEFAULTLIB:libcmt.lib" LINK_FLAGS_DEBUG "/NODEFAULTLIB:msvcrt.lib")
endif(WIN32)
target_include_directories(cubrid PRIVATE ${JAVA_INC} ${EP_INCLUDES} ${FLEX_INCLUDE_DIRS})

if(UNIX)
  target_link_libraries(cubrid LINK_PRIVATE -Wl,-whole-archive ${EP_LIBS} -Wl,-no-whole-archive)
  target_link_libraries(cubrid LINK_PUBLIC ${CMAKE_THREAD_LIBS_INIT} ${CMAKE_DL_LIBS})
  target_link_libraries(cubrid PUBLIC stdc++fs)
  target_link_libraries(cubrid PUBLIC rt)
  target_link_options(cubrid PRIVATE "LINKER:--exclude-libs,libssl.a:libcrypto.a:libstdc++.a")
  # keep the replaced global operator new and delete local to libcubrid (see memory_wrapper.cpp)
  target_link_options(cubrid PRIVATE "LINKER:--version-script=${BASE_DIR}/memory_wrapper.map")
  set_property(TARGET cubrid APPEND PROPERTY LINK_DEPENDS ${BASE_DIR}/memory_wrapper.map)

  # Add TBB
  target_include_directories(cubrid PUBLIC ${TBB_INCLUDES})
  target_link_libraries(cubrid LINK_PRIVATE ${TBB_LIBS})
  add_dependencies(cubrid ${TBB_TARGETS})

  # take libstdc++ from its own archive ahead of cascci, which exports the copy it links statically
  target_link_libraries(cubrid LINK_PRIVATE -Wl,-Bstatic stdc++ -Wl,-Bdynamic)
  # bind libcubrid's own function references at link time, so the template instances of the executable
  # or of cascci do not take them over with a different operator new and delete
  target_link_options(cubrid PRIVATE "LINKER:-Bsymbolic-functions")
else(UNIX)
  target_link_libraries(cubrid LINK_PRIVATE ${EP_LIBS})
endif(UNIX)
# for dblink
target_link_libraries(cubrid PUBLIC cascci)

add_dependencies(cubrid ${EP_TARGETS} gen_loader_grammar gen_loader_lexer gen_csql_grammar gen_csql_lexer)

if(AT_LEAST_ONE_UNIT_TEST)
  if (WIN32)
  # in order to avoid adding all the functions used by unit tests in def file, it is more convenient to build a static
  # lib too. more compile time, but less head-ache
  # todo - is there any nicer way of doing this??
  add_library (cubrid-win-lib STATIC
    ${CUBRID_LIB_SOURCES}
    ${CUBRID_LIB_HEADERS}
    )

  target_compile_definitions(cubrid-win-lib PRIVATE
    SERVER_MODE
    EnableThreadMonitoring
    ${COMMON_DEFS}
    )

  target_link_libraries(cubrid-win-lib PRIVATE
    ws2_32
    cascci
    ${EP_LIBS}
    )

  target_include_directories(cubrid-win-lib PRIVATE
    ${EP_INCLUDES}
    ${FLEX_INCLUDE_DIRS}
    )

  add_dependencies(cubrid-win-lib ${EP_TARGETS})

  endif (WIN32)
endif (AT_LEAST_ONE_UNIT_TEST)

if(ENABLE_SYSTEMTAP)
  target_include_directories(cubrid PRIVATE ${CMAKE_BINARY_DIR})
  add_dependencies(cubrid gen_probes)
endif(ENABLE_SYSTEMTAP)

install(TARGETS cubrid
  RUNTIME DESTINATION ${CUBRID_BINDIR} COMPONENT Library
  LIBRARY DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
  )

install(FILES
  ${COMPAT_DIR}/dbi_compat.h
  DESTINATION ${CUBRID_INCLUDEDIR} COMPONENT Header
  RENAME dbi.h
  )
install(FILES
  ${COMPAT_DIR}/dbtran_def.h
  ${COMPAT_DIR}/dbtype_def.h
  ${COMPAT_DIR}/db_set_function.h
  ${COMPAT_DIR}/dbtype_function.h
  ${COMPAT_DIR}/db_date.h
  ${COMPAT_DIR}/db_elo.h
  ${COMPAT_DIR}/cache_time.h
  DESTINATION ${CUBRID_INCLUDEDIR} COMPONENT Header
  )

install(FILES
  ${BASE_DIR}/error_code.h
  DESTINATION ${CUBRID_INCLUDEDIR} COMPONENT Header
  )
install(FILES
  ${API_DIR}/cubrid_log.h
  DESTINATION ${CUBRID_INCLUDEDIR} COMPONENT Header
  )
install(FILES
  ${CM_COMMON_DIR}/cm_stat.h
  DESTINATION ${CUBRID_INCLUDEDIR} COMPONENT Header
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
