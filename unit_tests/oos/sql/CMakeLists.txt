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

project(test_oos_sql_project)

cmake_language(DEFER CALL oos_check_test_timeouts)

# =============================================================================
# SA_MODE tests (linked to cubridsa, in-process server)
# =============================================================================
file(GLOB TEST_SQL_SOURCES test_oos_sql_*.cpp)

# The parent directory holds helpers shared with the storage-level OOS tests (test_oos_error_log.hpp).
get_filename_component(TEST_OOS_DIR ${CMAKE_CURRENT_SOURCE_DIR} DIRECTORY)

foreach(src ${TEST_SQL_SOURCES})
  get_filename_component(test_name ${src} NAME_WE)

  add_executable(${test_name} ${src})
  target_link_libraries(${test_name} PRIVATE ${EP_LIBS} cubridsa GTest::gtest)
  target_compile_definitions(${test_name} PRIVATE ${COMMON_DEFS} SA_MODE)
  target_include_directories(${test_name} PRIVATE ${TEST_INCLUDES} ${CMAKE_CURRENT_SOURCE_DIR} ${TEST_OOS_DIR})
endforeach()

# Register SA_MODE tests
add_test(NAME test_oos_sql_crud COMMAND test_oos_sql_crud)
add_test(NAME test_oos_sql_ddl COMMAND test_oos_sql_ddl)
add_test(NAME test_oos_sql_delete COMMAND test_oos_sql_delete)
add_test(NAME test_oos_sql_boundary COMMAND test_oos_sql_boundary)
add_test(NAME test_oos_sql_update_delete COMMAND test_oos_sql_update_delete)
add_test(NAME test_oos_sql_txn COMMAND test_oos_sql_txn)
add_test(NAME test_oos_sql_bigone COMMAND test_oos_sql_bigone)
add_test(NAME test_oos_sql_eager_cleanup COMMAND test_oos_sql_eager_cleanup)
add_test(NAME test_oos_sql_storage COMMAND test_oos_sql_storage)
add_test(NAME test_oos_sql_show COMMAND test_oos_sql_show)
add_test(NAME test_oos_sql_cleanfiledb COMMAND test_oos_sql_cleanfiledb)
string(CONCAT oos_sql_deferred_write_preparation_filter
  "OosSqlDeferredWrite.Ownerless*:"
  "OosSqlDeferredWrite.CopyArea*:"
  "OosSqlDeferredWrite.Small*:"
  "OosSqlDeferredWrite.Workspace*:"
  "OosSqlDeferredWrite.InsertOwns*:"
  "OosSqlDeferredWrite.RawClientInsert*:"
  "OosSqlDeferredWrite.RedistributionRewrites*"
)
add_test(NAME test_oos_sql_deferred_write_preparation COMMAND test_oos_sql_deferred_write
  "--gtest_filter=${oos_sql_deferred_write_preparation_filter}")
string(CONCAT oos_sql_deferred_write_routing_filter
  "OosSqlDeferredWrite.RawCopyArea*:"
  "OosSqlDeferredWrite.RawClientUpdate*:"
  "OosSqlDeferredWrite.Prefetch*:"
  "OosSqlDeferredWrite.Pending*:"
  "OosSqlDeferredWrite.Finalization*:"
  "OosSqlDeferredWrite.Serialized*:"
  "OosSqlDeferredWrite.RedistributionFailure*:"
  "OosSqlDeferredWrite.Internal*:"
  "OosSqlDeferredWrite.ForcedOutline*:"
  "OosSqlDeferredWrite.RejectedDestination*:"
  "OosSqlDeferredWrite.LobPreparation*:"
  "OosSqlDeferredWrite.SupportedPartition*:"
  "OosSqlPacking.*"
)
add_test(NAME test_oos_sql_deferred_write_routing COMMAND test_oos_sql_deferred_write
  "--gtest_filter=${oos_sql_deferred_write_routing_filter}")
string(CONCAT oos_sql_deferred_write_duplicates_filter
  "OosSqlDeferredWrite.LoaderQueue*:"
  "OosSqlDeferredWrite.AllocationAndStorage*:"
  "OosSqlDeferredWrite.ConstraintFailure*:"
  "OosSqlDeferredWrite.Duplicate*:"
  "OosSqlDeferredWrite.AbandonedDuplicate*:"
  "OosSqlDeferredWrite.ReplaceProbe*"
)
add_test(NAME test_oos_sql_deferred_write_duplicates COMMAND test_oos_sql_deferred_write
  "--gtest_filter=${oos_sql_deferred_write_duplicates_filter}")
string(CONCAT oos_sql_deferred_write_updates_filter
  "OosSqlDeferredWrite.Update*:"
  "OosSqlDeferredWrite.Nonpartitioned*:"
  "OosSqlDeferredWrite.Rollback*"
)
add_test(NAME test_oos_sql_deferred_write_updates COMMAND test_oos_sql_deferred_write
  "--gtest_filter=${oos_sql_deferred_write_updates_filter}")
string(CONCAT oos_sql_deferred_write_scratch_filter
  "OosSqlDeferredWrite.Scratch*:"
  "OosSqlDeferredWrite.Nested*:"
  "OosSqlDeferredWrite.ForeignKeyCascade*:"
  "OosSqlDeferredWrite.Spillover*"
)
add_test(NAME test_oos_sql_deferred_write_scratch COMMAND test_oos_sql_deferred_write
  "--gtest_filter=${oos_sql_deferred_write_scratch_filter}")
add_test(NAME test_oos_sql_visible_version COMMAND test_oos_sql_visible_version)
add_test(NAME test_oos_sql_ownership COMMAND test_oos_sql_ownership)
add_test(NAME test_oos_sql_workspace_bytes COMMAND test_oos_sql_workspace_bytes)
add_test(NAME test_oos_sql_record_padding COMMAND test_oos_sql_record_padding)

set_tests_properties(
  test_oos_sql_crud test_oos_sql_ddl test_oos_sql_delete
  test_oos_sql_boundary test_oos_sql_update_delete test_oos_sql_txn
  test_oos_sql_bigone
  test_oos_sql_eager_cleanup
  test_oos_sql_storage
  test_oos_sql_show
  test_oos_sql_cleanfiledb
  test_oos_sql_deferred_write_preparation test_oos_sql_deferred_write_routing
  test_oos_sql_deferred_write_duplicates test_oos_sql_deferred_write_updates
  test_oos_sql_deferred_write_scratch
  test_oos_sql_visible_version
  test_oos_sql_ownership
  test_oos_sql_workspace_bytes
  test_oos_sql_record_padding
  PROPERTIES FIXTURES_REQUIRED OOS_DB RUN_SERIAL TRUE TIMEOUT 30
)

# OOS values survive a crash through their persisted inline-stub identity (CBRD-26950). Owns
# oosrecoverydb (fixture in the parent directory) because it kills a process that has the database
# open, and boots per test rather than once per binary. Multi-chunk loads plus two or three boots,
# one of them through the redo phase, need more headroom than the other SQL binaries.
add_test(NAME test_oos_sql_crash_recovery COMMAND test_oos_sql_crash_recovery)
set_tests_properties(
  test_oos_sql_crash_recovery
  PROPERTIES FIXTURES_REQUIRED OOS_RECOVERY_DB RUN_SERIAL TRUE TIMEOUT 60
)

# A _db_serial row reaches OOS only on small pages, so the serial binaries share oosserialdb, created with
# 4K pages (fixture in the parent directory).
add_test(NAME test_oos_sql_serial COMMAND test_oos_sql_serial)
set_tests_properties(
  test_oos_sql_serial
  PROPERTIES FIXTURES_REQUIRED OOS_SERIAL_DB RUN_SERIAL TRUE TIMEOUT 60
)

# A rolled-back NEXT VALUE on a serial with a long comment (CBRD-28073). Shares oosserialdb (4K pages).
add_test(NAME test_oos_sql_serial_rollback COMMAND test_oos_sql_serial_rollback)
set_tests_properties(
  test_oos_sql_serial_rollback
  PROPERTIES FIXTURES_REQUIRED OOS_SERIAL_DB RUN_SERIAL TRUE TIMEOUT 60
)

# The OOS stub reuse and DDL merge branches of a _db_serial row write (CBRD-28273). Shares oosserialdb (4K pages).
add_test(NAME test_oos_sql_serial_keep_form COMMAND test_oos_sql_serial_keep_form)
set_tests_properties(
  test_oos_sql_serial_keep_form
  PROPERTIES FIXTURES_REQUIRED OOS_SERIAL_DB RUN_SERIAL TRUE TIMEOUT 60
)

get_property(oos_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${oos_tests} APPEND PROPERTY ENVIRONMENT
  "CUBRID_CALL_STACK_DUMP_ON_ERROR=no" "CUBRID_CALL_STACK_DUMP_ACTIVATION_LIST=null")
