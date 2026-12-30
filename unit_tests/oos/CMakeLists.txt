#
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

project(test_oos_project)

function(oos_check_test_timeouts)
  get_property(oos_tests DIRECTORY PROPERTY TESTS)
  foreach(oos_test IN LISTS oos_tests)
    get_test_property(${oos_test} TIMEOUT oos_timeout)
    if(NOT oos_timeout MATCHES "^[0-9]+([.][0-9]+)?$" OR oos_timeout LESS_EQUAL 0 OR oos_timeout GREATER 60)
      message(FATAL_ERROR
        "Test ${oos_test} in ${CMAKE_CURRENT_SOURCE_DIR} must have a positive TIMEOUT no greater than 60")
    endif()
  endforeach()
endfunction()
cmake_language(DEFER CALL oos_check_test_timeouts)

include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/52eb8108c5bdec04579160ae17225d66034bd723.zip
)
FetchContent_MakeAvailable(googletest)

# =============================================================================
# SA_MODE tests (linked to cubridsa, standalone in-process server)
# =============================================================================
set(SA_MODE_TESTS
  test_oos
  test_oos_delete
  test_oos_reclaim
  test_oos_identity_stamp
  test_oos_eager_diagnostics
  test_oos_corrupted_slot
  test_oos_no_logging
  test_oos_remove_file
  test_oos_bestspace
  test_oos_growth_sweep
  test_oos_record_flags
  test_oos_read_time_bound
  test_oos_vacuum_retry_schedule
  test_vacuum_block_data_queue
  test_oos_reference_errors
  test_byte_span_writer
  test_oos_tde_gate
  test_oos_boundaries
  test_oos_workspace
  test_oos_spacedb
  test_oos_vacuum_retry_filter
  test_vacuum_sa_interrupt
  test_pgbuf_stats
)

foreach(test_name ${SA_MODE_TESTS})
  add_executable(${test_name} ${test_name}.cpp)
  target_link_libraries(${test_name} PRIVATE ${EP_LIBS} cubridsa GTest::gtest)
  target_compile_definitions(${test_name} PRIVATE ${COMMON_DEFS} SA_MODE)
  target_include_directories(${test_name} PRIVATE ${TEST_INCLUDES})
endforeach()

# Native SQL-log cache/decoder lifetime tests require neither a database nor WAL replay.
add_executable(test_oos_sql_log_cache test_oos_sql_log_cache.cpp)
target_link_libraries(test_oos_sql_log_cache PRIVATE ${EP_LIBS} cubridcs GTest::gtest)
target_compile_definitions(test_oos_sql_log_cache PRIVATE ${COMMON_DEFS} CS_MODE)
target_include_directories(test_oos_sql_log_cache PRIVATE ${TEST_INCLUDES})
add_test(NAME test_oos_sql_log_cache COMMAND test_oos_sql_log_cache)
set_tests_properties(test_oos_sql_log_cache PROPERTIES TIMEOUT 30)

# applylogdb OOS row state on retry and skip (CBRD-28560), on an apply worker; no database is connected.
add_executable(test_oos_repl_retry test_oos_repl_retry.cpp)
target_link_libraries(test_oos_repl_retry PRIVATE ${EP_LIBS} cubridcs GTest::gtest)
target_compile_definitions(test_oos_repl_retry PRIVATE ${COMMON_DEFS} CS_MODE)
target_include_directories(test_oos_repl_retry PRIVATE ${TEST_INCLUDES})
add_test(NAME test_oos_repl_retry COMMAND test_oos_repl_retry)
set_tests_properties(test_oos_repl_retry PROPERTIES TIMEOUT 30)

# =============================================================================
# SERVER_MODE tests (linked to cubrid, in-process server with MVCC/threading)
# =============================================================================
set(SERVER_MODE_TESTS
  test_oos_server
  test_oos_delete_server
  test_oos_remove_file_server
  test_oos_mock_vacuum_server
  test_oos_vacuum_server
  test_oos_real_vacuum_server
  test_oos_server_crash_recovery
  test_oos_update_reuse_server
  test_pgbuf_conditional_latch_server
  test_pgbuf_ordered_refix_server
  test_pgbuf_oldest_unflush_lsa_server
  test_pgbuf_stats_server
  test_pgbuf_peek_stats_server
  test_vacuum_block_handoff_server
)

foreach(test_name ${SERVER_MODE_TESTS})
  add_executable(${test_name} ${test_name}.cpp)
  target_link_libraries(${test_name} PRIVATE ${EP_LIBS} cubrid GTest::gtest)
  target_compile_definitions(${test_name} PRIVATE ${COMMON_DEFS} SERVER_MODE)
  target_include_directories(${test_name} PRIVATE ${TEST_INCLUDES})
endforeach()

# =============================================================================
# CTest fixture: auto-create unittestdb before OOS tests, delete it after
#
# Every fixture setup and cleanup below reads the shared databases.txt to decide ownership while
# createdb/deletedb rewrite it in place, so they take one registry lock instead of running in parallel.
# =============================================================================
add_test(NAME oos_setup_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_unittestdb.sh"
)
set_tests_properties(oos_setup_db
  PROPERTIES FIXTURES_SETUP OOS_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_unittestdb.sh"
)
set_tests_properties(oos_cleanup_db
  PROPERTIES FIXTURES_CLEANUP OOS_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 30
)

# Script lifecycle regression uses a private sandbox utility, without a database fixture.
add_test(NAME test_oos_fixture_lifecycle
  COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_unittestdb_lifecycle.sh"
)
set_tests_properties(test_oos_fixture_lifecycle PROPERTIES TIMEOUT 30)

add_test(NAME test_oos_trigger_threshold
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_trigger_threshold.sh" startup
)
set_tests_properties(test_oos_trigger_threshold PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_test(NAME test_oos_trigger_threshold_system
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_trigger_threshold.sh" system
)
set_tests_properties(test_oos_trigger_threshold_system PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_test(NAME test_oos_trigger_threshold_replace
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_trigger_threshold.sh" replace
)
set_tests_properties(test_oos_trigger_threshold_replace PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_test(NAME test_oos_trigger_threshold_copy
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_trigger_threshold.sh" copy
)
set_tests_properties(test_oos_trigger_threshold_copy PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

# =============================================================================
# CTest fixtures: databases owned by a single binary
#
# A binary that turns logging off for its whole process, or that kills a writer and recovers, must
# not run against the shared unittestdb fixture: what it leaves behind would reach every other OOS
# binary. Each such binary gets its own database, recreated from scratch by its setup so its disk
# layout is always the one this build writes (CBRD-26950).
# =============================================================================
add_test(NAME oos_setup_no_logging_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosnologdb
)
set_tests_properties(oos_setup_no_logging_db
  PROPERTIES FIXTURES_SETUP OOS_NO_LOGGING_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_no_logging_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosnologdb
)
set_tests_properties(oos_cleanup_no_logging_db
  PROPERTIES FIXTURES_CLEANUP OOS_NO_LOGGING_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# test_vacuum_sa_interrupt needs log blocks that only its own VACUUM statements may consume.
add_test(NAME oos_setup_vacuum_interrupt_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" vacintrdb
)
set_tests_properties(oos_setup_vacuum_interrupt_db
  PROPERTIES FIXTURES_SETUP VACUUM_INTERRUPT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_vacuum_interrupt_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" vacintrdb
)
set_tests_properties(oos_cleanup_vacuum_interrupt_db
  PROPERTIES FIXTURES_CLEANUP VACUUM_INTERRUPT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# test_oos_corrupted_slot corrupts a slot of a buffered OOS page without logging the change; a process that
# dies before it repairs the slot can leave the damage on disk, so it owns a database of its own.
add_test(NAME oos_setup_corrupted_slot_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" ooscorruptdb
)
set_tests_properties(oos_setup_corrupted_slot_db
  PROPERTIES FIXTURES_SETUP OOS_CORRUPTED_SLOT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_corrupted_slot_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" ooscorruptdb
)
set_tests_properties(oos_cleanup_corrupted_slot_db
  PROPERTIES FIXTURES_CLEANUP OOS_CORRUPTED_SLOT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_setup_recovery_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosrecoverydb
)
set_tests_properties(oos_setup_recovery_db
  PROPERTIES FIXTURES_SETUP OOS_RECOVERY_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_recovery_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosrecoverydb
)
set_tests_properties(oos_cleanup_recovery_db
  PROPERTIES FIXTURES_CLEANUP OOS_RECOVERY_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# test_oos_server_crash_recovery stops a SERVER_MODE process in the middle of a commit and restarts the
# database, so it owns a database of its own.
add_test(NAME oos_setup_server_crash_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosservercrashdb
)
set_tests_properties(oos_setup_server_crash_db
  PROPERTIES FIXTURES_SETUP OOS_SERVER_CRASH_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_server_crash_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosservercrashdb
)
set_tests_properties(oos_cleanup_server_crash_db
  PROPERTIES FIXTURES_CLEANUP OOS_SERVER_CRASH_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# test_vacuum_block_handoff_server crashes and restarts the server, and it overflows the log block buffer of vacuum, so
# it owns a database, with small log blocks.
add_test(NAME oos_setup_vacuum_handoff_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    "CUBRID_VACUUM_LOG_BLOCK_PAGES=4"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" vacuumhandoffdb
)
set_tests_properties(oos_setup_vacuum_handoff_db
  PROPERTIES FIXTURES_SETUP OOS_VACUUM_HANDOFF_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_vacuum_handoff_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" vacuumhandoffdb
)
set_tests_properties(oos_cleanup_vacuum_handoff_db
  PROPERTIES FIXTURES_CLEANUP OOS_VACUUM_HANDOFF_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_setup_serial_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosserialdb --db-page-size=4K --log-page-size=4K
)
set_tests_properties(oos_setup_serial_db
  PROPERTIES FIXTURES_SETUP OOS_SERIAL_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_serial_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosserialdb
)
set_tests_properties(oos_cleanup_serial_db
  PROPERTIES FIXTURES_CLEANUP OOS_SERIAL_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# The storage format guard test patches the volume header of its own database and leaves it refused, so that
# this cleanup proves deletedb still removes a database that boot refuses.
add_test(NAME oos_setup_format_guard_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosformatdb
)
set_tests_properties(oos_setup_format_guard_db
  PROPERTIES FIXTURES_SETUP OOS_FORMAT_GUARD_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_format_guard_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosformatdb
)
set_tests_properties(oos_cleanup_format_guard_db
  PROPERTIES FIXTURES_CLEANUP OOS_FORMAT_GUARD_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

# Boot refuses a database whose volume header lacks this build's storage format stamp (pre-OOS 11.5 builds).
add_test(NAME test_oos_storage_format_guard
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_storage_format_guard.sh" oosformatdb
)
set_tests_properties(test_oos_storage_format_guard
  PROPERTIES FIXTURES_REQUIRED OOS_FORMAT_GUARD_DB TIMEOUT 60
)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_test(NAME oos_setup_concurrent_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_isolated_db.sh" oosconcurdb
)
set_tests_properties(oos_setup_concurrent_db
  PROPERTIES FIXTURES_SETUP OOS_CONCURRENT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

add_test(NAME oos_cleanup_concurrent_db
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cleanup_isolated_db.sh" oosconcurdb
)
set_tests_properties(oos_cleanup_concurrent_db
  PROPERTIES FIXTURES_CLEANUP OOS_CONCURRENT_DB RESOURCE_LOCK OOS_DATABASES_REGISTRY TIMEOUT 60
)

foreach(round RANGE 1 3)
  add_test(NAME test_oos_concurrent_insert_${round}
    COMMAND ${CMAKE_COMMAND} -E env
      "CUBRID=$ENV{CUBRID}"
      "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
      "PATH=$ENV{PATH}"
      "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_concurrent_insert.py"
      oosconcurdb "${CMAKE_CURRENT_BINARY_DIR}/concurrent-insert-${round}" --sessions 8 --rows 1500 --rounds 1
  )
  set_tests_properties(test_oos_concurrent_insert_${round}
    PROPERTIES FIXTURES_REQUIRED OOS_CONCURRENT_DB RESOURCE_LOCK OOS_CONCURRENT_DB TIMEOUT 60
  )
endforeach()

add_test(NAME test_oos_concurrent_insert_driver
  COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_oos_concurrent_insert_driver.py"
)
set_tests_properties(test_oos_concurrent_insert_driver PROPERTIES TIMEOUT 30)

# =============================================================================
# Register SA_MODE tests
# =============================================================================
add_test(NAME test_oos COMMAND test_oos)
add_test(NAME test_oos_boundaries COMMAND test_oos_boundaries)
set_tests_properties(test_oos_boundaries PROPERTIES FIXTURES_REQUIRED OOS_DB RESOURCE_LOCK OOS_SHARED_UNITTESTDB TIMEOUT 60)
add_test(NAME test_oos_delete COMMAND test_oos_delete)
# the OOS reclaimer and reclaim intents (ADR-0008, CBRD-27781): redo-only, tail first, link stamps, fail-stop.
add_test(NAME test_oos_reclaim COMMAND test_oos_reclaim)
# identity stamp contract: insert issues it, reads verify it, deletes require it (CBRD-26950).
add_test(NAME test_oos_identity_stamp COMMAND test_oos_identity_stamp)
# eager (non-MVCC) DML completes and diagnoses skipped OOS reclamation (CBRD-26950); the SQL-level
# test_oos_sql_eager_cleanup covers that unskipped eager reclamation actually reclaims.
add_test(NAME test_oos_eager_diagnostics COMMAND test_oos_eager_diagnostics)
# an occupied OOS slot that cannot be read is a corrupted chain, reported and skipped (CBRD-28277). Owns
# ooscorruptdb because it corrupts a buffered page without logging the change.
add_test(NAME test_oos_corrupted_slot COMMAND test_oos_corrupted_slot)
set_tests_properties(test_oos_corrupted_slot
  PROPERTIES FIXTURES_REQUIRED OOS_CORRUPTED_SLOT_DB RESOURCE_LOCK OOS_CORRUPTED_SLOT_DB TIMEOUT 60
)
# the identity stamp's logging precondition (CBRD-26950): distinct stamps across slot reuse need
# logged operations. Owns oosnologdb because log_set_no_logging() is process-global and one-way and
# what it writes is not recoverable.
add_test(NAME test_oos_no_logging COMMAND test_oos_no_logging)
set_tests_properties(test_oos_no_logging
  PROPERTIES FIXTURES_REQUIRED OOS_NO_LOGGING_DB RUN_SERIAL TRUE TIMEOUT 60
)
# a stand-alone VACUUM statement that is interrupted between log blocks fails, and the next one completes (CBRD-28428).
add_test(NAME test_vacuum_sa_interrupt COMMAND test_vacuum_sa_interrupt)
set_tests_properties(test_vacuum_sa_interrupt
  PROPERTIES FIXTURES_REQUIRED VACUUM_INTERRUPT_DB RESOURCE_LOCK VACUUM_INTERRUPT_DB TIMEOUT 60
)
add_test(NAME test_oos_remove_file COMMAND test_oos_remove_file)
add_test(NAME test_oos_bestspace COMMAND test_oos_bestspace)
# growth-gate incremental sweep: delete bursts must not grow the OOS file on re-insert (CBRD-26786).
add_test(NAME test_oos_growth_sweep COMMAND test_oos_growth_sweep)
# spacedb counts FILE_OOS under its own OOS category, not under HEAP, and its reply carries it (CBRD-27350).
add_test(NAME test_oos_spacedb COMMAND test_oos_spacedb)
# Page buffer statistics semantics in SA_MODE (CBRD-27266).
add_test(NAME test_pgbuf_stats COMMAND test_pgbuf_stats)
set_tests_properties(test_pgbuf_stats PROPERTIES FIXTURES_REQUIRED OOS_DB RESOURCE_LOCK OOS_SHARED_UNITTESTDB TIMEOUT 60)
# pure-logic test for separating record metadata from MVCC lifecycle flags.
add_test(NAME test_oos_record_flags COMMAND test_oos_record_flags)
# pure-logic test for keeping a parallel scan's OOS read time within the scan's time (CBRD-28074); no DB fixture.
add_test(NAME test_oos_read_time_bound COMMAND test_oos_read_time_bound)
# Allocation failures are simulated within this binary; it needs no database fixture.
add_test(NAME test_oos_reference_errors COMMAND test_oos_reference_errors)
set_tests_properties(test_oos_reference_errors PROPERTIES TIMEOUT 30)
# pure-logic test for the bounded writer used by oos_read; no DB fixture.
add_test(NAME test_byte_span_writer COMMAND test_byte_span_writer)
# pure-logic guard over the TDE user-data gate of the heap and OOS reclaim rcvindexes (CBRD-26668); no DB fixture.
add_test(NAME test_oos_tde_gate COMMAND test_oos_tde_gate)
# pure-logic test for the growing wait before vacuum runs an interrupted log block again (CBRD-28276); no DB fixture.
add_test(NAME test_oos_vacuum_retry_schedule COMMAND test_oos_vacuum_retry_schedule)
# pure-logic test for the per-block deferred-heap vacuum retry filter (CBRD-28819); no DB fixture.
add_test(NAME test_oos_vacuum_retry_filter COMMAND test_oos_vacuum_retry_filter)
# pure-logic test for the queue that hands log blocks over to vacuum (CBRD-28863); no DB fixture.
add_test(NAME test_vacuum_block_data_queue COMMAND test_vacuum_block_data_queue)
set_tests_properties(test_oos_record_flags test_oos_read_time_bound test_byte_span_writer test_oos_tde_gate
  test_oos_vacuum_retry_schedule test_oos_vacuum_retry_filter test_vacuum_block_data_queue
  PROPERTIES TIMEOUT 30)

set_tests_properties(
  test_oos_delete test_oos_remove_file test_oos_bestspace test_oos_growth_sweep test_oos_spacedb
  PROPERTIES FIXTURES_REQUIRED OOS_DB RESOURCE_LOCK OOS_SHARED_UNITTESTDB TIMEOUT 30
)
set_tests_properties(test_oos test_oos_identity_stamp test_oos_eager_diagnostics test_oos_reclaim
  PROPERTIES FIXTURES_REQUIRED OOS_DB RESOURCE_LOCK OOS_SHARED_UNITTESTDB TIMEOUT 60
)

# =============================================================================
# Register SERVER_MODE tests
# =============================================================================
add_test(NAME test_oos_server COMMAND test_oos_server)
add_test(NAME test_oos_delete_server COMMAND test_oos_delete_server)
add_test(NAME test_oos_remove_file_server COMMAND test_oos_remove_file_server)
add_test(NAME test_oos_mock_vacuum_server COMMAND test_oos_mock_vacuum_server)
add_test(NAME test_oos_vacuum_server COMMAND test_oos_vacuum_server)
string(CONCAT oos_real_vacuum_rows_filter
  "OosRealVacuum.SingleRowDeleteDrainsCompletely:"
  "OosRealVacuum.MultiChunkChainsDrainCompletely:"
  "OosRealVacuum.UpdateStaleVersionDrainsNewSurvives:"
  "OosRealVacuum.MultiVersionForwardChainDrains:"
  "OosRealVacuum.ChunkBoundaryExactSizes:"
  "OosRealVacuum.ReVacuumAfterDrainIsIdempotent"
)
add_test(NAME test_oos_real_vacuum_rows COMMAND test_oos_real_vacuum_server
  "--gtest_filter=${oos_real_vacuum_rows_filter}")
string(CONCAT oos_real_vacuum_snapshots_filter
  "OosRealVacuum.SnapshotBlocksReclaimThenDrains:"
  "OosRealVacuum.TwoReadersOldestSnapshotGatesReclaim:"
  "OosRealVacuum.UpdateSnapshotBlocksOldVersionReclaim:"
  "OosRealVacuum.LiveRowNeverReclaimed:"
  "OosRealVacuum.VacuumWaitsForHeapHeaderWithoutHoldingLastPage"
)
add_test(NAME test_oos_real_vacuum_snapshots COMMAND test_oos_real_vacuum_server
  "--gtest_filter=${oos_real_vacuum_snapshots_filter}")
# A' UPDATE notification (ADR-0008): the chains a committed UPDATE drops reach vacuum, and the page vacuum
# empties is reused by the next insert; a rolled-back UPDATE keeps its chain.
add_test(NAME test_oos_real_vacuum_update_notify COMMAND test_oos_real_vacuum_server
  "--gtest_filter=OosRealVacuumUpdateNotify.*")
# A committed UPDATE's notification (RVOOS_NOTIFY_VACUUM) can carry an MVCCID older than its log block's oldest
# visible MVCCID, and a log block can hold notifications only; vacuum must still reclaim the chains they name.
string(CONCAT oos_real_vacuum_notify_filter
  "OosRealVacuum.NotifyOlderThanBlockOldestKeepsBlockOrderAndDrains:"
  "OosRealVacuum.NotificationOnlyBlockIsProducedAndVacuumed"
)
add_test(NAME test_oos_real_vacuum_notify COMMAND test_oos_real_vacuum_server
  "--gtest_filter=${oos_real_vacuum_notify_filter}")

set_tests_properties(
  test_oos_server test_oos_delete_server test_oos_remove_file_server
  test_oos_mock_vacuum_server test_oos_vacuum_server
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Page buffer tests (CBRD-28379, CBRD-28573) that reuse the in-process server boot and the unittestdb fixture of the
# OOS tests.
add_test(NAME test_pgbuf_conditional_latch_server COMMAND test_pgbuf_conditional_latch_server)
add_test(NAME test_pgbuf_ordered_refix_server COMMAND test_pgbuf_ordered_refix_server)
set_tests_properties(
  test_pgbuf_conditional_latch_server test_pgbuf_ordered_refix_server
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Page buffer peek stats NULL-queue initialization test (CBRD-27267).
add_test(NAME test_pgbuf_peek_stats_server COMMAND test_pgbuf_peek_stats_server)
set_tests_properties(
  test_pgbuf_peek_stats_server
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "CUBRID_NUM_PRIVATE_CHAINS=0"
)

# No log block is lost when the vacuum master is late, or when there is no memory to keep the block (CBRD-28863). One
# test per case, because the restart cases boot the database twice.
add_test(NAME test_vacuum_block_handoff_late_master COMMAND test_vacuum_block_handoff_server
  --gtest_filter=VacuumBlockHandoff.LateMasterLosesNoBlock)
add_test(NAME test_vacuum_block_handoff_restart COMMAND test_vacuum_block_handoff_server
  --gtest_filter=VacuumBlockHandoff.RestartAfterShutdownFindsRefusedBlocks)
add_test(NAME test_vacuum_block_handoff_crash COMMAND test_vacuum_block_handoff_server
  --gtest_filter=VacuumBlockHandoff.RestartAfterCrashFindsRefusedBlocks)
set_tests_properties(
  test_vacuum_block_handoff_late_master test_vacuum_block_handoff_restart test_vacuum_block_handoff_crash
  PROPERTIES FIXTURES_REQUIRED OOS_VACUUM_HANDOFF_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Another page buffer test (CBRD-28528). The double write buffer is off, so that a page flush writes the volume itself
# and the test can make that write fail.
add_test(NAME test_pgbuf_oldest_unflush_lsa_server COMMAND test_pgbuf_oldest_unflush_lsa_server)
set_tests_properties(
  test_pgbuf_oldest_unflush_lsa_server
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "CUBRID_DOUBLE_WRITE_BUFFER_SIZE=0"
)

# Page buffer statistics semantics in SERVER_MODE (CBRD-27266).
add_test(NAME test_pgbuf_stats_server_dwb COMMAND test_pgbuf_stats_server --gtest_filter=PgbufStatsDwb.*)
set_tests_properties(
  test_pgbuf_stats_server_dwb
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)
add_test(NAME test_pgbuf_stats_server_nodwb COMMAND test_pgbuf_stats_server --gtest_filter=PgbufStatsNoDwb.*)
set_tests_properties(
  test_pgbuf_stats_server_nodwb
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "CUBRID_DOUBLE_WRITE_BUFFER_SIZE=0"
)

# A transaction older than a heap DROP must not write a heap that reuses the dropped file, or vacuum skips its
# records as the dropped file's (CBRD-27982).
add_test(NAME test_oos_real_vacuum_reused_heap COMMAND test_oos_real_vacuum_server
  --gtest_filter=OosRealVacuum.PreDropTransactionUpdateInNewHeapIsReclaimed)

set_tests_properties(
  test_oos_real_vacuum_rows test_oos_real_vacuum_snapshots test_oos_real_vacuum_update_notify
  test_oos_real_vacuum_notify test_oos_real_vacuum_reused_heap
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)

# The server reads CUBRID_<PARAMETER> at every parameter load, so these runs have a short page latch timeout and a
# vacuum wait for the heap header can fail. Debug builds stop at that timeout, so fault injection 800000
# (FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT) makes the wait fail at once instead. The list is set before the vacuum
# workers exist and never changes. UnrelatedHeapVacuumedWhileHeaderLookupKeepsFailing needs one vacuum worker
# (CUBRID_VACUUM_WORKER_COUNT=1). With ten, a second worker vacuums the unrelated heap's block while the first one
# retries the held header, so the case passes even if vacuum retries in place.
set(OOS_HEADER_HELD_ENV
  "CUBRID_PAGE_LATCH_TIMEOUT_IN_MSECS=2000;CUBRID_FAULT_INJECTION_IDS=800000;CUBRID_VACUUM_WORKER_COUNT=1")
string(CONCAT oos_real_vacuum_latch_timeout_filter
  "OosRealVacuumHeaderHeld.HomeRowOosReclaimedAfterHeaderLookupFailure:"
  "OosRealVacuumHeaderHeld.RelocatedRowOosReclaimedAfterHeaderLookupFailure:"
  "OosRealVacuumHeaderHeld.UnrelatedHeapVacuumedWhileHeaderLookupKeepsFailing:"
  "OosRealVacuumHeaderHeld.UnrelatedRowInSameBlockVacuumedWhileHeaderLookupKeepsFailing:"
  "OosRealVacuumHeaderHeld.UnrelatedRowInSameBlockVacuumedWhileHomePageFixTimesOut:"
  "OosRealVacuumHeaderHeld.LiveOosRowInsidVacuumDoesNotWaitForHeldHeapHeader"
)
add_test(NAME test_oos_real_vacuum_latch_timeout
  COMMAND test_oos_real_vacuum_server "--gtest_filter=${oos_real_vacuum_latch_timeout_filter}"
)
string(CONCAT oos_real_vacuum_latch_timeout_retry_filter
  "OosRealVacuumHeaderHeld.FailingHeapCostsOneLookupPerRun:"
  "OosRealVacuumHeaderHeld.SkippedPageIsVacuumedWhileHeaderLookupOfAnotherHeapKeepsFailing:"
  "OosRealVacuumHeaderHeld.ShortFailureLeavesTheBlockToARunOneSecondLater"
)
add_test(NAME test_oos_real_vacuum_latch_timeout_retry
  COMMAND test_oos_real_vacuum_server "--gtest_filter=${oos_real_vacuum_latch_timeout_retry_filter}"
)
# A failure that lasts doubles the wait before each next run of its log block (CBRD-28276). The case watches the runs
# for 10 seconds and waits about 5 more for the run that finishes the block, so it runs alone.
add_test(NAME test_oos_real_vacuum_latch_timeout_backoff
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumHeaderHeld.LastingFailureWaitsTwiceAsLongAfterEachRun
)
# The notification of a committed UPDATE names only its heap, so the same failed header lookup defers it.
string(CONCAT oos_real_vacuum_latch_timeout_notify_filter
  "OosRealVacuumHeaderHeld.UpdateNotificationDeferredWhileHeaderHeldThenReclaimed:"
  "OosRealVacuumHeaderHeld.UpdateNotificationDeferralLeavesRestOfBlockToVacuum:"
  "OosRealVacuumHeaderHeld.FailingHeapNotificationsCostOneLookupPerRun"
)
add_test(NAME test_oos_real_vacuum_latch_timeout_notify
  COMMAND test_oos_real_vacuum_server "--gtest_filter=${oos_real_vacuum_latch_timeout_notify_filter}"
)
# Stopping the vacuum workers ends vacuum for the rest of the process, so this case runs alone.
add_test(NAME test_oos_real_vacuum_latch_timeout_shutdown
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumHeaderHeld.Shutdown*
)
# The held header interrupts the first run of a delete's block. Its rerun releases the home page while the OOS reclaim
# runs, and another vacuum worker may finish the page meanwhile (CBRD-28022).
add_test(NAME test_oos_real_vacuum_latch_timeout_reclaim_hold
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumHeaderHeldReclaimHold.*
)
set_tests_properties(
  test_oos_real_vacuum_latch_timeout test_oos_real_vacuum_latch_timeout_retry
  test_oos_real_vacuum_latch_timeout_backoff test_oos_real_vacuum_latch_timeout_notify
  test_oos_real_vacuum_latch_timeout_shutdown test_oos_real_vacuum_latch_timeout_reclaim_hold
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "${OOS_HEADER_HELD_ENV}"
)
# A release build skips the case, because a real page latch timeout adds its own wait to each run. ctest then reports
# it as skipped, not passed.
set_tests_properties(test_oos_real_vacuum_latch_timeout_backoff PROPERTIES SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]")

# Narrowed OOS-deferred block reruns skip completed B-tree vacuum and unrelated heaps (CBRD-28819); enable
# VACUUM_ER_LOG_{ERROR,BTREE,HEAP,WORKER,JOBS} (4249) to observe per-run work directly in the server log.
add_test(NAME test_oos_real_vacuum_narrow_retry_heap
  COMMAND test_oos_real_vacuum_server
    "--gtest_filter=OosRealVacuumHeaderHeld.DeferredHeapRerunSkipsUnrelatedHeapAndBtree"
)
add_test(NAME test_oos_real_vacuum_narrow_retry_notify
  COMMAND test_oos_real_vacuum_server
    "--gtest_filter=OosRealVacuumHeaderHeld.DeferredNotificationRerunSkipsUnrelatedHeapAndBtree"
)
add_test(NAME test_oos_real_vacuum_narrow_retry_two_heaps
  COMMAND test_oos_real_vacuum_server
    "--gtest_filter=OosRealVacuumHeaderHeld.TwoDeferredHeapsNarrowToRemainingHeapThenFinish"
)
add_test(NAME test_oos_real_vacuum_narrow_retry_dropped_heap
  COMMAND test_oos_real_vacuum_server
    "--gtest_filter=OosRealVacuumHeaderHeld.DroppedDeferredHeapCompletesBlockAndClearsFilter"
)
set_tests_properties(
  test_oos_real_vacuum_narrow_retry_heap
  test_oos_real_vacuum_narrow_retry_notify
  test_oos_real_vacuum_narrow_retry_two_heaps
  test_oos_real_vacuum_narrow_retry_dropped_heap
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "${OOS_HEADER_HELD_ENV};CUBRID_ER_LOG_VACUUM=4249"
)

add_test(NAME test_oos_real_vacuum_narrow_retry_reclaim_fault
  COMMAND test_oos_real_vacuum_server
    "--gtest_filter=OosRealVacuumReclaimFaultNarrow.ReclaimDeferralRerunSkipsUnrelatedHeapAndBtree"
)
set_tests_properties(
  test_oos_real_vacuum_narrow_retry_reclaim_fault
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "CUBRID_VACUUM_WORKER_COUNT=1;CUBRID_ER_LOG_VACUUM=4249"
)

# A timed-out wait in vacuum's reclaim of a committed UPDATE's dropped chain leaves the log block for a later run
# instead of stopping the server (CBRD-28377). The cases inject the failure through a unit-test hook, so they need
# no fault injection list.
add_test(NAME test_oos_real_vacuum_reclaim_fault
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumReclaimFault.*
)
set_tests_properties(test_oos_real_vacuum_reclaim_fault
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Vacuum releases the heap pages of a removed row before the row's OOS reclaim runs, so an INSERT that needs the heap
# header does not wait for the reclaim (CBRD-28022). A unit-test hook holds the reclaim. The Reusable case removes the
# emptied home page during the hold, as another vacuum worker may.
add_test(NAME test_oos_real_vacuum_reclaim_hold
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumReclaimHold.*:OosRealVacuumReclaimHoldReusable.*
)
set_tests_properties(test_oos_real_vacuum_reclaim_hold
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)

# When vacuum cannot log the OOS reclaim intent of a relocated row, the abort restores the row's forward record, and no
# INSERT may have taken its slot (CBRD-28820, CBRD-27858). Fault injection 800002
# (FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL) fails the intent once per vacuum worker, so the case uses one worker.
add_test(NAME test_oos_real_vacuum_intent_fail
  COMMAND test_oos_real_vacuum_server --gtest_filter=OosRealVacuumIntentFail.*
)
# A release build has no fault injection and skips the case. ctest then reports it as skipped, not passed.
set_tests_properties(test_oos_real_vacuum_intent_fail
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
    ENVIRONMENT "CUBRID_FAULT_INJECTION_IDS=800002;CUBRID_VACUUM_WORKER_COUNT=1"
    SKIP_REGULAR_EXPRESSION "\\[  SKIPPED \\]"
)

# test_oos_update_reuse_server updates rows of user tables, which a SERVER_MODE binary booted without a client cannot
# create; this fixture creates them in unittestdb in standalone mode (CBRD-27230).
add_test(NAME oos_setup_update_reuse_tables
  COMMAND ${CMAKE_COMMAND} -E env
    "CUBRID=$ENV{CUBRID}"
    "CUBRID_DATABASES=$ENV{CUBRID_DATABASES}"
    "PATH=$ENV{PATH}"
    bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_update_reuse_tables.sh"
)
set_tests_properties(oos_setup_update_reuse_tables
  PROPERTIES FIXTURES_SETUP OOS_UPDATE_REUSE_TABLES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 60
)
string(CONCAT oos_update_reuse_write_filter
  "OosUpdateReuse.UnassignedChainsAreReusedNotRewritten:"
  "OosUpdateReuse.ReplicatesAReusedColumnAsAMarkerInAttributeOrder:"
  "OosUpdateReuse.FlushMarkWritesTheOosItemsWithTheirRow:"
  "OosUpdateReuse.InPlaceUpdateWritesNewChains:"
  "OosUpdateReuse.IncrementReusesTheOtherColumnsChains:"
  "OosUpdateReuse.IncrementReusesTheOtherColumnsChainsUnderReplication:"
  "OosUpdateReuseSetupRow.*"
  "-OosUpdateReuseSetupRow.VacuumReclaimsOnlyTheChainAPartitionRowDrops:"
  "OosUpdateReuseSetupRow.VacuumReclaimsTheSourceChainsOfARowThatReusedThemAndMoved:"
  "OosUpdateReuseSetupRow.RollbackOfAMoveAfterReuseKeepsTheSourceChains"
)
add_test(NAME test_oos_update_reuse_write COMMAND test_oos_update_reuse_server
  "--gtest_filter=${oos_update_reuse_write_filter}")
string(CONCAT oos_update_reuse_reclaim_filter
  "OosUpdateReuse.MixedUpdateDropsOnlyTheAssignedChain:"
  "OosUpdateReuse.VacuumReclaimsAReusedChainOnceAVersionDropsIt:"
  "OosUpdateReuse.SnapshotOfTheReusingVersionHoldsTheReclaim:"
  "OosUpdateReuse.OldSnapshotAcrossInPlaceRewriteOfReusedChainMatchesNewChains:"
  "OosUpdateReuse.OldSnapshotReadsTheReusedChainAfterTheRowIsDeleted:"
  "OosUpdateReuseSetupRow.VacuumReclaimsOnlyTheChainAPartitionRowDrops:"
  "OosUpdateReuseSetupRow.VacuumReclaimsTheSourceChainsOfARowThatReusedThemAndMoved"
)
add_test(NAME test_oos_update_reuse_reclaim COMMAND test_oos_update_reuse_server
  "--gtest_filter=${oos_update_reuse_reclaim_filter}")
string(CONCAT oos_update_reuse_rollback_filter
  "OosUpdateReuse.PartialRollbackCancelsOnlyTheLaterDrop:"
  "OosUpdateReuse.PartialRollbackCancelsOnlyTheLaterDropUnderReplication:"
  "OosUpdateReuse.SavepointRollbackDropsTheMarkersWithTheirRow:"
  "OosUpdateReuse.TransactionRollbackKeepsTheChains:"
  "OosUpdateReuseSetupRow.RollbackOfAMoveAfterReuseKeepsTheSourceChains"
)
add_test(NAME test_oos_update_reuse_rollback COMMAND test_oos_update_reuse_server
  "--gtest_filter=${oos_update_reuse_rollback_filter}")
set_tests_properties(
  test_oos_update_reuse_write test_oos_update_reuse_reclaim test_oos_update_reuse_rollback
  PROPERTIES FIXTURES_REQUIRED "OOS_DB;OOS_UPDATE_REUSE_TABLES" RUN_SERIAL TRUE TIMEOUT 60
)

# Each of the 4 cases boots the database in two children in turn (8 boots); the second child waits up to 40 seconds
# for vacuum.
add_test(NAME test_oos_server_crash_recovery COMMAND test_oos_server_crash_recovery
  --gtest_filter=OosServerCrashRecovery.*)
set_tests_properties(
  test_oos_server_crash_recovery
  PROPERTIES FIXTURES_REQUIRED OOS_SERVER_CRASH_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Vacuum releases the heap pages of a removed row before its OOS reclaim runs (CBRD-28022): a crash after another
# transaction reused the row's slot, before the vacuum sysop ends, must keep that row and finish the reclaim.
add_test(NAME test_oos_server_vacuum_crash_recovery COMMAND test_oos_server_crash_recovery
  --gtest_filter=OosServerVacuumCrashRecovery.*)
set_tests_properties(
  test_oos_server_vacuum_crash_recovery
  PROPERTIES FIXTURES_REQUIRED OOS_SERVER_CRASH_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Vacuum keeps the wait before an interrupted log block runs again only in memory (CBRD-28276): after a restart the
# block runs again and finishes.
add_test(NAME test_oos_server_vacuum_restart COMMAND test_oos_server_crash_recovery
  --gtest_filter=OosServerVacuumRestart.*)
set_tests_properties(
  test_oos_server_vacuum_restart
  PROPERTIES FIXTURES_REQUIRED OOS_SERVER_CRASH_DB RUN_SERIAL TRUE TIMEOUT 60
)

# Note: add_test vs. gtest_discover_tests
# - Prefer add_test if you want to share global setup/teardown, which speeds up test
# - Prefer gtest_discover_tests for isolation between tests, at the cost of test speed
# - Since we do not need isolation here, we use add_test above.

add_subdirectory(sql)

# Real standalone loader/workspace routes require installed utilities, like the DB fixtures.
# Each GoogleTest case owns a private registry and database; never use shared unittestdb here.
string(CONCAT oos_workspace_loader_filter
  "OosWorkspaceTest.StandaloneLoaderStoresOos:"
  "OosWorkspaceTest.LoaderRejectsEveryBigoneUserRecord:"
  "OosWorkspaceTest.LoaderPreservesForwardAndBackwardReferences"
)
add_test(NAME test_oos_workspace_loader COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_loader_filter}")
string(CONCAT oos_workspace_insert_filter
  "OosWorkspaceTest.WorkspaceInsertUsesReservedOid:"
  "OosWorkspaceTest.InsertRollbackReclaimsFlushedChain"
)
add_test(NAME test_oos_workspace_insert COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_insert_filter}")
string(CONCAT oos_workspace_storage_policy_filter
  "OosWorkspaceTest.PartitionsOwnSeparateOosFiles:"
  "OosWorkspaceTest.LoaderHonorsStoragePolicy"
)
add_test(NAME test_oos_workspace_storage_policy COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_storage_policy_filter}")
string(CONCAT oos_workspace_update_filter
  "OosWorkspaceTest.WorkspaceUpdateRollbackCommitAndDelete:"
  "OosWorkspaceTest.SuccessfulNoLoggingLoadStoresOos"
)
add_test(NAME test_oos_workspace_update COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_update_filter}")
string(CONCAT oos_workspace_load_failure_filter
  "OosWorkspaceTest.FailedUniqueLoadRollsBackWithoutOrphans:"
  "OosWorkspaceTest.FilteredDuplicateLeavesNoOrphanAndContinues"
)
add_test(NAME test_oos_workspace_load_failure COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_load_failure_filter}")
string(CONCAT oos_workspace_lob_filter
  "OosWorkspaceTest.WorkspaceUpdatePreservesExternalLobFiles:"
  "OosWorkspaceTest.PartitionMovementTransfersOwnership"
)
add_test(NAME test_oos_workspace_lob COMMAND test_oos_workspace
  "--gtest_filter=${oos_workspace_lob_filter}")
set_tests_properties(
  test_oos_workspace_loader test_oos_workspace_insert test_oos_workspace_update
  test_oos_workspace_storage_policy test_oos_workspace_load_failure test_oos_workspace_lob
  PROPERTIES TIMEOUT 60
)

get_property(oos_tests DIRECTORY PROPERTY TESTS)
foreach(oos_test IN LISTS oos_tests)
  foreach(oos_fixture_property FIXTURES_REQUIRED FIXTURES_SETUP FIXTURES_CLEANUP)
    get_test_property(${oos_test} ${oos_fixture_property} oos_fixture)
    if(oos_fixture)
      set_tests_properties(${oos_test} PROPERTIES RUN_SERIAL TRUE)
    endif()
  endforeach()
endforeach()
set_property(TEST ${oos_tests} APPEND PROPERTY ENVIRONMENT
  "CUBRID_CALL_STACK_DUMP_ON_ERROR=no" "CUBRID_CALL_STACK_DUMP_ACTIVATION_LIST=null")
