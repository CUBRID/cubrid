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
  ${EXECUTABLES_DIR}/compactdb_cl.c
  ${EXECUTABLES_DIR}/compactdb_common.c
  ${EXECUTABLES_DIR}/csql.c
  ${EXECUTABLES_DIR}/csql_result.c
  ${EXECUTABLES_DIR}/csql_result_format.c
  ${EXECUTABLES_DIR}/csql_session.c
  ${EXECUTABLES_DIR}/csql_support.c
  ${EXECUTABLES_DIR}/extract_schema.cpp
  ${EXECUTABLES_DIR}/file_hash.c
  ${EXECUTABLES_DIR}/unload_object.c
  ${EXECUTABLES_DIR}/unload_object_file.c
  ${EXECUTABLES_DIR}/unload_schema.c  
  ${EXECUTABLES_DIR}/unloaddb.c
  ${EXECUTABLES_DIR}/util_common.c
  ${EXECUTABLES_DIR}/util_cs.c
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
  ${COMPAT_DIR}/db_function.cpp
  ${COMPAT_DIR}/db_info.c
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

set (COMPAT_HEADERS
  ${COMPAT_DIR}/dbtype_def.h
  ${COMPAT_DIR}/db_function.hpp
  ${COMPAT_DIR}/db_json.hpp
  ${COMPAT_DIR}/db_json_allocator.hpp
  ${COMPAT_DIR}/db_json_path.hpp
  ${COMPAT_DIR}/db_json_types_internal.hpp
  ${COMPAT_DIR}/db_set.h
  ${COMPAT_DIR}/db_set_function.h
  ${COMPAT_DIR}/dbtype_function.h
  ${COMPAT_DIR}/dbtype_function.i
  ${COMPAT_DIR}/db_admin.h
  )

set(BASE_SOURCES
  ${BASE_DIR}/area_alloc.c
  ${BASE_DIR}/base64.c
  ${BASE_DIR}/chartype.c
  ${BASE_DIR}/databases_file.c
  ${BASE_DIR}/dtoa.c
  ${BASE_DIR}/dynamic_array.c
  ${BASE_DIR}/encryption.c
  ${BASE_DIR}/environment_variable.c
  ${BASE_DIR}/error_context.cpp
  ${BASE_DIR}/error_manager.c
  ${BASE_DIR}/fault_injection.c
  ${BASE_DIR}/fileline_location.cpp
  ${BASE_DIR}/fixed_alloc.c
  ${BASE_DIR}/filesys_temp.cpp
  ${BASE_DIR}/cubrid_getopt_long.c
  ${BASE_DIR}/ini_parser.c
  ${BASE_DIR}/intl_support.c
  ${BASE_DIR}/json_builder.cpp
  ${BASE_DIR}/language_support.c
  ${BASE_DIR}/locale_helper.cpp
  ${BASE_DIR}/locale_support.c
  ${BASE_DIR}/lockfree_bitmap.cpp
  ${BASE_DIR}/mem_block.cpp
  ${BASE_DIR}/memory_alloc.c
  ${BASE_DIR}/memory_hash.c
  ${BASE_DIR}/memory_monitor_cl.cpp
  ${BASE_DIR}/memory_private_allocator.cpp
  ${BASE_DIR}/message_catalog.c
  ${BASE_DIR}/misc_string.c
  ${BASE_DIR}/mprec.c
  ${BASE_DIR}/packer.cpp
  ${BASE_DIR}/hide_password.cpp
  ${BASE_DIR}/get_clock_freq.c
  ${BASE_DIR}/perf.cpp
  ${BASE_DIR}/perf_monitor.c
  ${BASE_DIR}/pinnable_buffer.cpp
  ${BASE_DIR}/pinning.cpp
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
  ${BASE_DIR}/variable_string.c
  ${BASE_DIR}/xml_parser.c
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
  ${BASE_DIR}/lockfree_bitmap.hpp
  ${BASE_DIR}/mem_block.hpp
  ${BASE_DIR}/memory_monitor_cl.hpp
  ${BASE_DIR}/memory_monitor_common.hpp
  ${BASE_DIR}/memory_reference_store.hpp
  ${BASE_DIR}/memory_private_allocator.hpp
  ${BASE_DIR}/msgcat_set_log.hpp
  ${BASE_DIR}/packable_object.hpp
  ${BASE_DIR}/packer.hpp
  ${BASE_DIR}/perf.hpp
  ${BASE_DIR}/perf_def.hpp
  ${BASE_DIR}/perf_monitor.h
  ${BASE_DIR}/pinning.hpp
  ${BASE_DIR}/pinnable_buffer.hpp
  ${BASE_DIR}/porting_inline.hpp
  ${BASE_DIR}/printer.hpp
  ${BASE_DIR}/scope_exit.hpp
  ${BASE_DIR}/string_buffer.hpp
  ${BASE_DIR}/resource_tracker.hpp
  ${BASE_DIR}/ddl_log.h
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
  ${CONNECTION_DIR}/connection_less.cpp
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
  ${COMMUNICATION_DIR}/network_common.cpp
  ${COMMUNICATION_DIR}/network_callback_cl.cpp
  ${COMMUNICATION_DIR}/network_interface_cl.c
  ${COMMUNICATION_DIR}/stream_client.c
  ${COMMUNICATION_DIR}/stream_debug_echo.cpp
  ${COMMUNICATION_DIR}/network_cl.c
  ${COMMUNICATION_DIR}/network_histogram.cpp
  )

set(DEBUGGING_HEADERS
  ${DEBUGGING_DIR}/type_helper.hpp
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
  ${PARSER_DIR}/func_type.cpp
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
  ${QUERY_DIR}/qfile_tuple_layout.c
  ${QUERY_DIR}/execute_schema.c
  ${QUERY_DIR}/domain_rules.c
  ${QUERY_DIR}/execute_statement.c
  ${QUERY_DIR}/expr_compile.c
  ${QUERY_DIR}/numeric_opfunc.c
  ${QUERY_DIR}/query_cl.c
  ${QUERY_DIR}/query_dump.c
  ${QUERY_DIR}/regu_var.cpp
  ${QUERY_DIR}/string_opfunc.c
  ${QUERY_DIR}/string_regex.cpp
  ${QUERY_DIR}/string_regex_std.cpp
  ${QUERY_DIR}/string_regex_re2.cpp
  ${QUERY_DIR}/xasl_to_stream.c
  )
set(QUERY_HEADERS
  ${QUERY_DIR}/like_match_lockstep.i
  ${QUERY_DIR}/query_monitoring.hpp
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
  ${OBJECT_DIR}/object_accessor.c
  ${OBJECT_DIR}/object_description.cpp
  ${OBJECT_DIR}/object_domain.c
  ${OBJECT_DIR}/object_domain_convert.cpp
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
  ${SP_DIR}/pl_signature.cpp
  ${SP_DIR}/pl_comm.c
  ${SP_DIR}/pl_struct_compile.cpp
  ${SP_DIR}/sp_catalog.cpp
  )

set(METHOD_SOURCES
  ${METHOD_DIR}/method_callback.cpp
  ${METHOD_DIR}/method_error.cpp
  ${METHOD_DIR}/method_oid_handler.cpp
  ${METHOD_DIR}/method_query_handler.cpp
  ${METHOD_DIR}/method_query_result.cpp
  ${METHOD_DIR}/method_query_util.cpp
  ${METHOD_DIR}/method_struct_parameter_info.cpp
  ${METHOD_DIR}/method_struct_invoke.cpp
  ${METHOD_DIR}/method_struct_value.cpp
  ${METHOD_DIR}/method_struct_oid_info.cpp
  ${METHOD_DIR}/method_struct_query.cpp
  ${METHOD_DIR}/method_struct_schema_info.cpp
  ${METHOD_DIR}/method_schema_info.cpp
  ${METHOD_DIR}/query_method.cpp
  )

set(TRANSACTION_SOURCES
  ${TRANSACTION_DIR}/boot_cl.c
  ${TRANSACTION_DIR}/client_credentials.cpp
  ${TRANSACTION_DIR}/flashback_cl.c
  ${TRANSACTION_DIR}/locator.c
  ${TRANSACTION_DIR}/locator_cl.c
  ${TRANSACTION_DIR}/lock_table.c
  ${TRANSACTION_DIR}/log_comm.c
  ${TRANSACTION_DIR}/log_compress.c
  ${TRANSACTION_DIR}/log_lsa.cpp
  ${TRANSACTION_DIR}/log_writer.c
  ${TRANSACTION_DIR}/transaction_cl.c
  )
set(TRANSACTION_HEADERS
  ${TRANSACTION_DIR}/client_credentials.hpp
  ${TRANSACTION_DIR}/flashback_cl.h
  ${TRANSACTION_DIR}/log_archives.hpp
  ${TRANSACTION_DIR}/log_common_impl.h
  ${TRANSACTION_DIR}/log_lsa.hpp
  ${TRANSACTION_DIR}/log_record.hpp
  ${TRANSACTION_DIR}/log_storage.hpp
  ${TRANSACTION_DIR}/log_volids.hpp
  ${TRANSACTION_DIR}/transaction_global.hpp
  )

set(STORAGE_SOURCES
  ${STORAGE_DIR}/byte_order.c
  ${STORAGE_DIR}/es.c
  ${STORAGE_DIR}/es_common.c
  ${STORAGE_DIR}/es_posix.c
  ${STORAGE_DIR}/file_io.c
  ${STORAGE_DIR}/oid.c
  ${STORAGE_DIR}/statistics_cl.c
  ${STORAGE_DIR}/storage_common.c
  ${STORAGE_DIR}/tde.c
  )

set(XASL_SOURCES
  ${XASL_DIR}/access_json_table.cpp
  ${XASL_DIR}/xasl_analytic.cpp
  ${XASL_DIR}/xasl_predicate.cpp
  ${XASL_DIR}/xasl_unpack_info.cpp
  ${XASL_DIR}/xasl_stream.cpp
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
  )

set(LOADDB_SOURCES
  ${LOADDB_DIR}/load_common.cpp
  ${LOADDB_DIR}/load_db.c
  ${LOADDB_DIR}/load_object.c
  )

set(LOADDB_HEADERS
  ${LOADDB_DIR}/load_common.hpp
  ${LOADDB_DIR}/load_object.h
  )

set(API_SOURCES
  ${API_DIR}/cubrid_log.c
  )

set(API_HEADERS
  ${API_DIR}/cubrid_log.h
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

set (HISTOGRAM_SOURCES
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_cl.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_builder.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_reader.cpp
  ${OPTIMIZER_HISTOGRAM_DIR}/row_snapshot_cl.cpp
  )

set (HISTOGRAM_HEADERS
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_cl.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/row_snapshot_cl.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_builder.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_reader.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_bucketizer.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/histogram_sampler_sr.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/reservoir_sampler.hpp
  ${OPTIMIZER_HISTOGRAM_DIR}/hyperloglog.hpp
  )

list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/heartbeat.c)
if(UNIX)
  list(APPEND EXECUTABLE_SOURCES ${EXECUTABLES_DIR}/checksumdb.c)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/tcp.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/dynamic_load.c)
  list(APPEND TRANSACTION_SOURCES ${TRANSACTION_DIR}/log_applier_sql_log.c)
  list(APPEND TRANSACTION_SOURCES ${TRANSACTION_DIR}/log_applier.c)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_coordinator.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_task_queue.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_result_queue.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_inflight.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_gate.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_pending.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_worker.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_worker_context.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_wset_label.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_stat.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_stat_store.cpp)
  list(APPEND TRANSACTION_SOURCES ${APPLIER_DIR}/log_applier_stat_print.cpp)
  list(APPEND STORAGE_SOURCES ${STORAGE_DIR}/es_owfs.c)
  SET_SOURCE_FILES_PROPERTIES(
    ${EXECUTABLES_DIR}/checksumdb.c
    PROPERTIES LANGUAGE CXX
  )
else(UNIX)
  list(APPEND CONNECTION_SOURCES ${CONNECTION_DIR}/wintcp.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/rand.c)
  list(APPEND BASE_SOURCES ${BASE_DIR}/tz_compile.c)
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
  ${EXECUTABLES_DIR}/compactdb_cl.c
  ${EXECUTABLES_DIR}/compactdb_common.c
  ${EXECUTABLES_DIR}/csql.c
  ${EXECUTABLES_DIR}/csql_result.c
  ${EXECUTABLES_DIR}/csql_result_format.c
  ${EXECUTABLES_DIR}/csql_session.c
  ${EXECUTABLES_DIR}/csql_support.c
  ${EXECUTABLES_DIR}/file_hash.c
  ${EXECUTABLES_DIR}/unload_object.c
  ${EXECUTABLES_DIR}/unload_object_file.c
  ${EXECUTABLES_DIR}/unload_schema.c
  ${EXECUTABLES_DIR}/unloaddb.c
  ${EXECUTABLES_DIR}/util_common.c
  ${EXECUTABLES_DIR}/util_cs.c
  ${COMPAT_SOURCES}
  ${BASE_SOURCES}
  ${HEAPLAYER_SOURCES}
  ${CONNECTION_SOURCES}
  ${CONNECTION_TCP_SOURCE}
  ${COMMUNICATION_SOURCES}
  ${PARSER_DIR}/cnf.c
  ${PARSER_DIR}/compile.c
  ${PARSER_DIR}/double_byte_support.c
  ${PARSER_DIR}/keyword.c
  ${PARSER_DIR}/method_transform.c
  ${PARSER_DIR}/name_resolution.c
  ${PARSER_DIR}/parse_dbi.c
  ${PARSER_DIR}/parse_evaluate.c
  ${PARSER_DIR}/parse_tree.c
  ${PARSER_DIR}/parse_tree_cl.c
  ${PARSER_DIR}/parser_support.c
  ${PARSER_DIR}/query_result.c
  ${PARSER_DIR}/scanner_support.c
  ${PARSER_DIR}/semantic_check.c
  ${PARSER_DIR}/show_meta.c
  ${PARSER_DIR}/type_checking.c
  ${PARSER_DIR}/view_transform.c
  ${PARSER_DIR}/xasl_generation.c
  ${OPTIMIZER_SOURCES}
  ${REWRITER_SOURCES}
  ${QUERY_SOURCES}
  ${OBJECT_SOURCES}
  ${SP_SOURCES}
  ${METHOD_SOURCES}
  ${TRANSACTION_SOURCES}
  ${STORAGE_SOURCES}
  ${ES_SOURCES}
  ${PROBES_OBJECT}
  ${XASL_SOURCES}
  ${LOADDB_SOURCES}
  ${API_SOURCES}
  ${PARALLEL_SCAN_SOURCES}
  ${PARALLEL_QUERY_EXECUTE_SOURCES}
  ${HISTOGRAM_SOURCES}
  PROPERTIES LANGUAGE CXX
  )
SET_SOURCE_FILES_PROPERTIES(
  ${CSQL_GRAMMAR_OUTPUT}
  ${CSQL_LEXER_OUTPUT}
  ${COMPAT_SOURCES_C}
  PROPERTIES LANGUAGE C
  )
if(UNIX)
  # a failed allocation of parser memory throws std::bad_alloc through these C files (PT_TRY_ALLOC, parse_tree.h)
  set_source_files_properties(${CSQL_GRAMMAR_OUTPUT} ${CSQL_LEXER_OUTPUT} PROPERTIES COMPILE_FLAGS -fexceptions)
endif(UNIX)

set(CUBRIDCS_SOURCES
  ${EXECUTABLE_SOURCES}
  ${EXECUTABLE_HEADERS}
  ${COMPAT_SOURCES}
  ${COMPAT_SOURCES_C}
  ${BASE_HEADERS}
  ${BASE_SOURCES}
  ${DEBUGGING_HEADERS}
  ${ES_SOURCES}
  ${COMMUNICATION_SOURCES}
  ${CONNECTION_SOURCES}
  ${CONNECTION_HEADERS}
  ${CONNECTION_TCP_SOURCE}
  ${HEAPLAYER_SOURCES}
  ${OBJECT_HEADERS}
  ${OBJECT_SOURCES}
  ${OPTIMIZER_SOURCES}
  ${REWRITER_SOURCES}
  ${PARSER_HEADERS}
  ${PARSER_SOURCES}
  ${PROBES_OBJECT}
  ${QUERY_HEADERS}
  ${QUERY_SOURCES}
  ${SP_SOURCES}
  ${METHOD_SOURCES}
  ${TRANSACTION_HEADERS}
  ${TRANSACTION_SOURCES}
  ${STORAGE_SOURCES}
  ${XASL_HEADERS}
  ${XASL_SOURCES}
  ${LOADDB_SOURCES}
  ${LOADDB_HEADERS}
  ${API_SOURCES}
  ${API_HEADERS}
  ${PARALLEL_SCAN_SOURCES}
  ${PARALLEL_SCAN_HEADERS}
  ${PARALLEL_QUERY_EXECUTE_SOURCES}
  ${PARALLEL_QUERY_EXECUTE_HEADERS}
  ${HISTOGRAM_SOURCES}
  ${HISTOGRAM_HEADERS}
  )

# Sets up a client library target built from CUBRIDCS_SOURCES. libcubridcs and libcubridcs_mc share it.
function(cubrid_add_cs_library target)
  add_library(${target} SHARED ${CUBRIDCS_SOURCES})
  set_target_properties(${target} PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")

  target_compile_definitions(${target} PRIVATE CS_MODE CUBRID_EXPORTING ${COMMON_DEFS})
  target_include_directories(${target} PRIVATE ${FLEX_INCLUDE_DIRS} ${EP_INCLUDES})
  if(UNIX)
    target_link_libraries(${target} LINK_PRIVATE -Wl,-whole-archive ${EP_LIBS} -Wl,-no-whole-archive)
    target_link_libraries(${target} PUBLIC stdc++fs)
    target_link_libraries(${target} LINK_PUBLIC ${CMAKE_THREAD_LIBS_INIT} ${CMAKE_DL_LIBS})
    target_link_libraries(${target} LINK_PUBLIC rt)
    target_link_options(${target} PRIVATE "LINKER:--exclude-libs,libssl.a:libcrypto.a")
  else(UNIX)
    target_link_libraries(${target} LINK_PRIVATE ${EP_LIBS})
  endif(UNIX)
  # for dblink
  target_link_libraries(${target} PUBLIC cascci)

  add_dependencies(${target} gen_csql_grammar gen_csql_lexer gen_loader_grammar gen_loader_lexer)
  add_dependencies(${target} ${EP_TARGETS})

  if(ENABLE_SYSTEMTAP)
    target_include_directories(${target} PRIVATE ${CMAKE_BINARY_DIR})
    add_dependencies(${target} gen_probes)
  endif(ENABLE_SYSTEMTAP)

  install(TARGETS ${target}
    RUNTIME DESTINATION ${CUBRID_BINDIR} COMPONENT Library
    LIBRARY DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
    )
endfunction(cubrid_add_cs_library)

# libcubridcs: the client library for all client programs, with one connection to a server per process.
cubrid_add_cs_library(cubridcs)
if(WIN32)
  set_source_files_properties(${HEAPLAYERS_DIR}/customheaps.cpp PROPERTIES COMPILE_FLAGS -Od)
  SET_SOURCE_FILES_PROPERTIES(
    ${CSQL_GRAMMAR_OUTPUT}
    ${LOADER_GRAMMAR_OUTPUT}
    ${CSQL_LEXER_OUTPUT}
    ${LOADER_LEXER_OUTPUT}
    PROPERTIES COMPILE_FLAGS /WX-
  )
  set_source_files_properties(${BISON_csql_grammar_OUTPUTS} PROPERTIES COMPILE_FLAGS "${COMPILE_FLAGS} -Og-")
  target_compile_definitions(cubridcs PRIVATE YY_NO_UNISTD_H)
  target_link_libraries(cubridcs LINK_PRIVATE ws2_32)
  set_target_properties(cubridcs PROPERTIES LINK_FLAGS "/DEF:\"${CMAKE_SOURCE_DIR}/win/cubridcs/cubridcs.def\"" LINK_FLAGS_RELEASE "/NODEFAULTLIB:libcmt.lib" LINK_FLAGS_DEBUG "/NODEFAULTLIB:msvcrt.lib")
endif(WIN32)

# libcubridcs_mc: the same sources built with MULTI_CONN_TO_A_SERVER, so that a process can open more connections
# (sub-clients) to a server. The thread local variables and the checks for the session parameters of a sub-client
# cost the other programs, so only the programs that use sub-clients should load it (for a utility run by cub_admin,
# return LIB_UTIL_CS_MC_NAME from util_get_library_name () in util_admin.c). Never load both libraries in one process:
# they export the same symbols.
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  cubrid_add_cs_library(cubridcs_mc)
  target_compile_definitions(cubridcs_mc PRIVATE MULTI_CONN_TO_A_SERVER)
endif()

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
