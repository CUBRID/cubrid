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

project (test_log_applier)

# The coordinator's bookkeeping modules (in-flight list, gate, pending list, task and result queues) keep their
# state in file statics and are not exported from cubridcs, so their sources are compiled into the test; cubridcs
# supplies the error manager and the other client runtime they call. The worker module is compiled in too: its
# sub-client calls (db_restart_sub, db_shutdown_sub) need a server, and test_log_applier_worker.cpp defines them
# in place of cubridcs's. Coordinator effects on the legacy applier state are callbacks, so its scheduling can be
# tested without a server connection.
set (TEST_LOG_APPLIER_SRC
  test_main.cpp
  test_log_applier_coordinator.cpp
  test_log_applier_inflight.cpp
  test_log_applier_gate.cpp
  test_log_applier_pending.cpp
  test_log_applier_queues.cpp
  test_log_applier_wset_label.cpp
  test_log_applier_worker_context.cpp
  ${APPLIER_DIR}/log_applier_coordinator.cpp
  ${APPLIER_DIR}/log_applier_inflight.cpp
  ${APPLIER_DIR}/log_applier_gate.cpp
  ${APPLIER_DIR}/log_applier_pending.cpp
  ${APPLIER_DIR}/log_applier_task_queue.cpp
  ${APPLIER_DIR}/log_applier_result_queue.cpp
  ${APPLIER_DIR}/log_applier_worker.cpp
  ${APPLIER_DIR}/log_applier_worker_context.cpp
  ${APPLIER_DIR}/log_applier_wset_label.cpp
  )

# The worker test drives the sub-client session of each worker (db_restart_sub, db_shutdown_sub), which only
# the multi-connection client has. applylogdb loads libcubridcs_mc, so the test is built the same way: with
# MULTI_CONN_TO_A_SERVER and linked to cubridcs_mc. The single-connection build runs every task alone and is not
# tested here.
list(APPEND TEST_LOG_APPLIER_SRC test_log_applier_worker.cpp)

SET_SOURCE_FILES_PROPERTIES(
  ${TEST_LOG_APPLIER_SRC}
  PROPERTIES LANGUAGE CXX
  )

add_executable(test_log_applier
  ${TEST_LOG_APPLIER_SRC}
  )

target_compile_definitions(test_log_applier PRIVATE
  CS_MODE
  MULTI_CONN_TO_A_SERVER
  ${COMMON_DEFS}
  )

target_include_directories(test_log_applier PRIVATE
  ${TEST_INCLUDES}
  )

target_link_libraries(test_log_applier PRIVATE
  test_common
  )
if(UNIX)
  target_link_libraries(test_log_applier PRIVATE
    cubridcs_mc
    ${CMAKE_THREAD_LIBS_INIT}
    )
else()
  message( SEND_ERROR "log applier unit testing is for unix")
endif ()

# test_log_applier_worker.cpp fails the allocation of one worker's batch results (__wrap_malloc). Only the
# references of the objects linked into the test go to the wrapper, so the client library allocates as usual.
target_link_options(test_log_applier PRIVATE "LINKER:--wrap=malloc")

add_dependencies(test_log_applier
  ${TESTS_EXTERNAL_TARGETS}
  )

# The tests below reach static functions of log_applier.c by compiling it into their own source, so they take the
# defines of libcubridcs, which the applier is built into. -ffunction-sections with --gc-sections drops what they do
# not reach: libcubridcs exports few of the symbols the rest of log_applier.c calls.
function (test_log_applier_private target)
  SET_SOURCE_FILES_PROPERTIES(${ARGN} PROPERTIES LANGUAGE CXX)
  add_executable(${target} ${ARGN})
  target_compile_definitions(${target} PRIVATE
    CS_MODE
    ${COMMON_DEFS}
    )
  target_include_directories(${target} PRIVATE
    ${TEST_INCLUDES}
    ${APPLIER_DIR}
    )
  target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(${target} PRIVATE "LINKER:--gc-sections")
  if(UNIX)
    target_link_libraries(${target} PRIVATE
      cubridcs
      ${CMAKE_THREAD_LIBS_INIT}
      ${CMAKE_DL_LIBS}
      )
  else()
    message( SEND_ERROR "log applier unit testing is for unix")
  endif ()
  add_dependencies(${target}
    ${TESTS_EXTERNAL_TARGETS}
    )
endfunction ()

# Parsing and lookup of the applied-transaction markers a restart loads (la_applied_tx_marker_set_add_list,
# la_applied_tx_marker_exists).
test_log_applier_private(test_log_applier_marker
  test_main.cpp
  test_log_applier_marker.cpp
  )
target_link_libraries(test_log_applier_marker PRIVATE test_common)

# Allocation failures inside log_applier.c. The string unpacking it calls is in object_representation.c, compiled in
# too, so that GNU --wrap=malloc reaches its allocation as well; the test fails one allocation of a given size at a
# time. run_allocation_fault.py builds the same test from an existing build tree, with AddressSanitizer if asked.
test_log_applier_private(test_log_applier_allocation_fault
  test_log_applier_allocation_fault.cpp
  ${OBJECT_DIR}/object_representation.c
  )
target_link_options(test_log_applier_allocation_fault PRIVATE "LINKER:--wrap=malloc" "LINKER:--wrap=realloc")

# When the apply info row is stored and what a failed store leaves behind (la_apply_info_store, its thread, the store
# the main loop makes without the thread). Only the multi-connection client starts the thread, so this test is built
# as test_log_applier is. The test defines the client calls that need a server.
SET_SOURCE_FILES_PROPERTIES(test_log_applier_apply_info.cpp PROPERTIES LANGUAGE CXX)
add_executable(test_log_applier_apply_info
  test_main.cpp
  test_log_applier_apply_info.cpp
  ${APPLIER_DIR}/log_applier_coordinator.cpp
  ${APPLIER_DIR}/log_applier_inflight.cpp
  ${APPLIER_DIR}/log_applier_gate.cpp
  ${APPLIER_DIR}/log_applier_pending.cpp
  ${APPLIER_DIR}/log_applier_task_queue.cpp
  ${APPLIER_DIR}/log_applier_result_queue.cpp
  ${APPLIER_DIR}/log_applier_wset_label.cpp
  ${APPLIER_DIR}/log_applier_stat.cpp
  ${APPLIER_DIR}/log_applier_stat_store.cpp
  )
target_compile_definitions(test_log_applier_apply_info PRIVATE
  CS_MODE
  MULTI_CONN_TO_A_SERVER
  ${COMMON_DEFS}
  )
target_include_directories(test_log_applier_apply_info PRIVATE
  ${TEST_INCLUDES}
  ${APPLIER_DIR}
  )
target_compile_options(test_log_applier_apply_info PRIVATE -ffunction-sections -fdata-sections)
target_link_options(test_log_applier_apply_info PRIVATE "LINKER:--gc-sections")
target_link_libraries(test_log_applier_apply_info PRIVATE
  test_common
  cubridcs_mc
  ${CMAKE_THREAD_LIBS_INIT}
  ${CMAKE_DL_LIBS}
  )
add_dependencies(test_log_applier_apply_info
  ${TESTS_EXTERNAL_TARGETS}
  )

# Every test needs CUBRID set to an installed CUBRID when ctest runs: the client library reads its message catalogs
# and locales from it. None of them needs a server or a database.
add_test(NAME test_log_applier COMMAND test_log_applier)
add_test(NAME test_log_applier_marker COMMAND test_log_applier_marker)
add_test(NAME test_log_applier_allocation_fault COMMAND test_log_applier_allocation_fault)
add_test(NAME test_log_applier_apply_info COMMAND test_log_applier_apply_info)
set_tests_properties(test_log_applier test_log_applier_marker test_log_applier_allocation_fault
  test_log_applier_apply_info
  PROPERTIES TIMEOUT 300
  )

# Not registered: test_marker_stream_id.py creates a database with cub_admin of a debug build (upgradedb
# --apply-script-list) over the resources of an installed CUBRID, so it is run by hand after a full debug build.
