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

# Engine code driven along the paths TLC finds in a TLA+ spec (cubrid-unit-test skill, "TLA+ spec to unit test").
# One binary per spec directory; one ctest entry per path file (a cfg of the spec), so a change selects only the
# paths through the code it touched.

project(test_tla_paths)

if(NOT TARGET GTest::gtest)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/52eb8108c5bdec04579160ae17225d66034bd723.zip
  )
  FetchContent_MakeAvailable(googletest)
endif()

function(tla_paths_check_test_timeouts)
  get_property(tla_tests DIRECTORY PROPERTY TESTS)
  foreach(tla_test IN LISTS tla_tests)
    get_test_property(${tla_test} TIMEOUT tla_timeout)
    if(NOT tla_timeout MATCHES "^[0-9]+$" OR tla_timeout LESS_EQUAL 0 OR tla_timeout GREATER 60)
      message(FATAL_ERROR "Test ${tla_test} in ${CMAKE_CURRENT_SOURCE_DIR} must have a TIMEOUT from 1 to 60")
    endif()
    # a second label names the item's spec directory, which the selective run samples by (tools/unit-select)
    get_test_property(${tla_test} LABELS tla_labels)
    list(LENGTH tla_labels tla_label_count)
    if(tla_label_count LESS 2)
      message(FATAL_ERROR "Test ${tla_test} in ${CMAKE_CURRENT_SOURCE_DIR} must have LABELS \"tla;<spec dir>\"")
    endif()
  endforeach()
endfunction()
cmake_language(DEFER CALL tla_paths_check_test_timeouts)

# tla_path_items(<binary> <spec dir>): one ctest item per path file of the spec directory, tla_<cfg>, and
# tla_<cfg>_mc, the same path under glibc's MALLOC_CHECK_=3 MALLOC_PERTURB_=165 (the memory check variant).
# an optional third argument is the spec module of a directory that holds two: only its path files are the binary's
# an optional fourth is the items' prefix (default tla_), for a second binary that drives the same paths from the other
# process (tla_master_ for cub_master's side), and a fifth a regular expression of the cfgs the binary has no item for
function(tla_path_items binary spec_dir)
  file(GLOB path_files RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/${spec_dir} ${CMAKE_CURRENT_SOURCE_DIR}/${spec_dir}/${ARGV2}*.path)
  set(prefix tla_)
  if(ARGC GREATER 3)
    set(prefix ${ARGV3})
  endif()
  foreach(path_file ${path_files})
    string(REGEX REPLACE "[.]path$" "" cfg ${path_file})
    if(ARGC GREATER 4 AND cfg MATCHES "${ARGV4}")
      continue()
    endif()
    foreach(variant "" "_mc")
      add_test(NAME ${prefix}${cfg}${variant} COMMAND ${binary} ${CMAKE_CURRENT_SOURCE_DIR}/${spec_dir}/${path_file})
      # twice the slowest item under ctest -j 8 on a loaded host (27.5 s, a MethodFold _mc item, #710)
      set_tests_properties(${prefix}${cfg}${variant} PROPERTIES TIMEOUT 60 LABELS "tla;${spec_dir}")
      if(variant STREQUAL "_mc")
        set_tests_properties(${prefix}${cfg}${variant} PROPERTIES ENVIRONMENT "MALLOC_CHECK_=3;MALLOC_PERTURB_=165")
      endif()
      # the sockets named by a database (the PL server's sp_<db>.sock, the adoption socket CUBRID_adopt_<db>) go
      # under CUBRID_TMP: the install's own, not the user's, which every lane's items share under the same names;
      # and no path drives the PL server, whose failed start leaves boot_restart_server waiting with no bound
      set_property(TEST ${prefix}${cfg}${variant} APPEND PROPERTY ENVIRONMENT "CUBRID_TMP=$ENV{CUBRID}/tmp"
        "CUBRID_STORED_PROCEDURE=no")
    endforeach()
  endforeach()
endfunction()

# CBRD-27430-slot (docs/tla/CBRD-27430-slot in the tooling repository): one core's concurrency slot pool, driven
# in-process with no database (SERVER_MODE thread entries, the slot daemon's steps called by the test).
add_executable(test_slot_lend_paths test_slot_lend_paths.cpp)
target_link_libraries(test_slot_lend_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_slot_lend_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_slot_lend_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_slot_lend_paths CBRD-27430-slot)

# CBRD-27430-kill (docs/tla/CBRD-27430-kill in the tooling repository): a fold session thread, KILL TRANSACTION against
# it and the count of the shutdown's abort. The server is booted in-process (SERVER_MODE) on a database of the test's
# own, which every path uses in turn.
add_executable(test_kill_wake_paths test_kill_wake_paths.cpp)
target_link_libraries(test_kill_wake_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_kill_wake_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_kill_wake_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_kill_wake_paths CBRD-27430-kill KillWake)

# CBRD-27430-kill, KillRetry (docs/tla/CBRD-27430-kill in the tooling repository): xlogtb_kill_tran_index retry
# loop under shared cub_server PID. Reuses KILL_PATHS_DB.
add_executable(test_kill_retry_paths test_kill_retry_paths.cpp)
target_link_libraries(test_kill_retry_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_kill_retry_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_kill_retry_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_kill_retry_paths CBRD-27430-kill KillRetry)

# CBRD-27430-detach-2pc, Detach2PC (docs/tla/CBRD-27430-detach-2pc in the tooling repository): SQL 2PC prepared
# transactions alongside XA prepare at detach and retire boundaries. Reuses KILL_PATHS_DB.
add_executable(test_detach_2pc_paths test_detach_2pc_paths.cpp)
target_link_libraries(test_detach_2pc_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_detach_2pc_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_detach_2pc_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_detach_2pc_paths CBRD-27430-detach-2pc Detach2PC)

# CBRD-27430-files, ToolPaths (docs/tla/CBRD-27430-files in the tooling repository): which file operation a thin loaddb
# or unloaddb does for the server of another host. Code of the tool's process: linked to the tool's library, no server.
add_executable(test_tool_paths_paths test_tool_paths_paths.cpp)
target_link_libraries(test_tool_paths_paths PRIVATE ${EP_LIBS} cubridsa GTest::gtest)
target_compile_definitions(test_tool_paths_paths PRIVATE ${COMMON_DEFS} SA_MODE)
target_include_directories(test_tool_paths_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_tool_paths_paths CBRD-27430-files ToolPaths)

set(KILL_PATHS_DB_SCRIPTS ${CMAKE_CURRENT_SOURCE_DIR}/../oos/scripts)
# a databases.txt per database: a boot reads its file while another fixture's createdb or deletedb rewrites a shared one
# (ER_CFG_NO_FILE)
set(TLA_PATHS_DBS $ENV{CUBRID_DATABASES}/tla)
add_test(NAME tla_kill_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/killpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" killpathsdb)
set_tests_properties(tla_kill_setup_db PROPERTIES FIXTURES_SETUP KILL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-kill")
add_test(NAME tla_kill_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/killpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" killpathsdb)
set_tests_properties(tla_kill_cleanup_db PROPERTIES FIXTURES_CLEANUP KILL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-kill")
get_property(kill_tests DIRECTORY PROPERTY TESTS)
foreach(kill_test IN LISTS kill_tests)
  if(kill_test MATCHES "^tla_(KillWake|KillRetry|Detach2PC)")
    set_property(TEST ${kill_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/killpathsdb" "KILL_PATHS_DB=killpathsdb")
    set_tests_properties(${kill_test} PROPERTIES FIXTURES_REQUIRED KILL_PATHS_DB RESOURCE_LOCK KILL_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-U3 RecvStop (docs/tla/CBRD-27430-U3 in the tooling repository): a log receiver told to stop while it
# waits for its peer's log. The server is booted in-process (SERVER_MODE) on a database of the test's own, the
# receiver's HA thread group runs in it and the test is the peer's server.
add_executable(test_recv_stop_paths test_recv_stop_paths.cpp)
target_link_libraries(test_recv_stop_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_recv_stop_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_recv_stop_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_recv_stop_paths CBRD-27430-U3 RecvStop)

add_test(NAME tla_recv_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/recvpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" recvpathsdb)
set_tests_properties(tla_recv_setup_db PROPERTIES FIXTURES_SETUP RECV_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U3")
add_test(NAME tla_recv_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/recvpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" recvpathsdb)
set_tests_properties(tla_recv_cleanup_db PROPERTIES FIXTURES_CLEANUP RECV_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U3")
get_property(recv_tests DIRECTORY PROPERTY TESTS)
foreach(recv_test IN LISTS recv_tests)
  if(recv_test MATCHES "^tla_RecvStop")
    set_property(TEST ${recv_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/recvpathsdb" "RECV_PATHS_DB=recvpathsdb")
    set_tests_properties(${recv_test} PROPERTIES FIXTURES_REQUIRED RECV_PATHS_DB RESOURCE_LOCK RECV_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-U3, the server's side of the HA thread groups (docs/tla/CBRD-27430-U3 in the tooling repository):
# CopyLogFd (a receiver's copy log against the server's lookup of its own log) and ApplyOwner (the owner record of the
# appliers). The server is booted in-process (SERVER_MODE) on a database of the test's own.
add_executable(test_ha_group_paths test_ha_group_paths.cpp)
target_link_libraries(test_ha_group_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_ha_group_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_ha_group_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_ha_group_paths CBRD-27430-U3 CopyLogFd)
tla_path_items(test_ha_group_paths CBRD-27430-U3 ApplyOwner)
# the old loop of the applier state table is the code's (H1, CBRD-28704): its mutants get items with that fix
tla_path_items(test_ha_group_paths CBRD-27430-U3 ApplySlots tla_ "[.]mutant-old-loop(-lost)?$")
# cub_master's mutants are test_ha_master_paths' items: the server's side follows their paths; so is the run whose
# QSend was dropped (the notice that never reaches cub_master shows only at its MasterRecv)
tla_path_items(test_ha_group_paths CBRD-27430-U3 HaGroupImpl tla_
  "([.]mutant-(stop-from-job|no-dead-on-close|no-restart|no-escalation|quit-as-ended)|Trace[.]reject-dropped-q-send)$")

# HaGroupImpl from cub_master's side: cub_master's own sources in a binary of their own, the test as the server on
# its connection. master.c's main is renamed in this directory only, so the test's main is the binary's.
set(TLA_PATHS_MASTER_SOURCES
  ${CMAKE_SOURCE_DIR}/src/executables/master.c
  ${CMAKE_SOURCE_DIR}/src/executables/master_request.c
  ${CMAKE_SOURCE_DIR}/src/executables/master_util.c
  ${CMAKE_SOURCE_DIR}/src/executables/master_heartbeat.c
  ${CMAKE_SOURCE_DIR}/src/executables/master_server_monitor.cpp)
set_source_files_properties(${TLA_PATHS_MASTER_SOURCES} PROPERTIES LANGUAGE CXX)
set_source_files_properties(${CMAKE_SOURCE_DIR}/src/executables/master.c PROPERTIES COMPILE_DEFINITIONS "main=cub_master_main")
add_executable(test_ha_master_paths test_ha_master_paths.cpp ${TLA_PATHS_MASTER_SOURCES})
target_link_libraries(test_ha_master_paths PRIVATE ${EP_LIBS} cubridcommon GTest::gtest)
target_compile_definitions(test_ha_master_paths PRIVATE ${COMMON_DEFS})
target_include_directories(test_ha_master_paths PRIVATE ${TEST_INCLUDES} ${EP_INCLUDES})

# the server's mutants are test_ha_group_paths' items: cub_master's side follows their paths
tla_path_items(test_ha_master_paths CBRD-27430-U3 HaGroupImpl tla_master_ "[.]mutant-(no-busy|notice-while-stopping)$")
# CBRD-27430-U3, HaLocalGroup (cbrd_27749-1): non-HA local thread groups in cub_master (ha_mode=off).
add_executable(test_ha_local_group_paths test_ha_local_group_paths.cpp ${TLA_PATHS_MASTER_SOURCES})
target_link_libraries(test_ha_local_group_paths PRIVATE ${EP_LIBS} cubridcommon GTest::gtest)
target_compile_definitions(test_ha_local_group_paths PRIVATE ${COMMON_DEFS})
target_include_directories(test_ha_local_group_paths PRIVATE ${TEST_INCLUDES} ${EP_INCLUDES})

tla_path_items(test_ha_local_group_paths CBRD-27430-U3 HaLocalGroup tla_master_)
get_property(master_tests DIRECTORY PROPERTY TESTS)
foreach(master_test IN LISTS master_tests)
  if(master_test MATCHES "^tla_master_")
    set_property(TEST ${master_test} APPEND PROPERTY ENVIRONMENT "CUBRID=$ENV{CUBRID}")
  endif()
endforeach()

add_test(NAME tla_ha_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/hapathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" hapathsdb)
set_tests_properties(tla_ha_setup_db PROPERTIES FIXTURES_SETUP HA_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U3")
add_test(NAME tla_ha_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/hapathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" hapathsdb)
set_tests_properties(tla_ha_cleanup_db PROPERTIES FIXTURES_CLEANUP HA_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U3")
get_property(ha_tests DIRECTORY PROPERTY TESTS)
foreach(ha_test IN LISTS ha_tests)
  if(ha_test MATCHES "^tla_(CopyLogFd|ApplyOwner|ApplySlots|HaGroupImpl)")
    set_property(TEST ${ha_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/hapathsdb" "HA_PATHS_DB=hapathsdb")
    set_tests_properties(${ha_test} PROPERTIES FIXTURES_REQUIRED HA_PATHS_DB RESOURCE_LOCK HA_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-reqend (docs/tla/CBRD-27430-reqend in the tooling repository): the request boundary of a fold session
# thread and the deferred wake of its transaction's self-lock waiters. The server is booted in-process (SERVER_MODE)
# on a database of the test's own; the session thread and a pool thread of its transaction are the model's processes.
add_executable(test_req_end_paths test_req_end_paths.cpp)
target_link_libraries(test_req_end_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_req_end_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_req_end_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_req_end_paths CBRD-27430-reqend)

add_test(NAME tla_reqend_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/reqendpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" reqendpathsdb)
set_tests_properties(tla_reqend_setup_db PROPERTIES FIXTURES_SETUP REQEND_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-reqend")
add_test(NAME tla_reqend_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/reqendpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" reqendpathsdb)
set_tests_properties(tla_reqend_cleanup_db PROPERTIES FIXTURES_CLEANUP REQEND_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-reqend")
get_property(reqend_tests DIRECTORY PROPERTY TESTS)
foreach(reqend_test IN LISTS reqend_tests)
  if(reqend_test MATCHES "^tla_ReqEnd")
    set_property(TEST ${reqend_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/reqendpathsdb" "REQEND_PATHS_DB=reqendpathsdb")
    set_tests_properties(${reqend_test} PROPERTIES FIXTURES_REQUIRED REQEND_PATHS_DB RESOURCE_LOCK REQEND_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A3 (docs/tla/CBRD-27430-A3 in the tooling repository): what enter_server () and exit_server () do around
# the calls of a folded session's client half. The server is booted in-process (SERVER_MODE) on a database of the
# test's own; the session thread is the model's process, a second thread holds the locks it waits for.
add_executable(test_fold_boundary_paths test_fold_boundary_paths.cpp)
target_link_libraries(test_fold_boundary_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_fold_boundary_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_fold_boundary_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_fold_boundary_paths CBRD-27430-A3)

add_test(NAME tla_a3_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a3pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" a3pathsdb)
set_tests_properties(tla_a3_setup_db PROPERTIES FIXTURES_SETUP A3_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A3")
add_test(NAME tla_a3_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a3pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a3pathsdb)
set_tests_properties(tla_a3_cleanup_db PROPERTIES FIXTURES_CLEANUP A3_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A3")
get_property(a3_tests DIRECTORY PROPERTY TESTS)
foreach(a3_test IN LISTS a3_tests)
  if(a3_test MATCHES "^tla_FoldBoundary")
    set_property(TEST ${a3_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a3pathsdb" "A3_PATHS_DB=a3pathsdb")
    set_tests_properties(${a3_test} PROPERTIES FIXTURES_REQUIRED A3_PATHS_DB RESOURCE_LOCK A3_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A4 (docs/tla/CBRD-27430-A4 in the tooling repository): the life of a session's client context. The
# server is booted in-process (SERVER_MODE) on a database of the test's own; two session threads boot the in-process
# client as a driver session does, a third comes to a session, a fourth runs the session control daemon's rounds.
add_executable(test_csc_sessions_paths test_csc_sessions_paths.cpp)
target_link_libraries(test_csc_sessions_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_csc_sessions_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_csc_sessions_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_csc_sessions_paths CBRD-27430-A4)

add_test(NAME tla_a4_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a4pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" a4pathsdb)
set_tests_properties(tla_a4_setup_db PROPERTIES FIXTURES_SETUP A4_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A4")
add_test(NAME tla_a4_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a4pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a4pathsdb)
set_tests_properties(tla_a4_cleanup_db PROPERTIES FIXTURES_CLEANUP A4_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A4")
get_property(a4_tests DIRECTORY PROPERTY TESTS)
foreach(a4_test IN LISTS a4_tests)
  if(a4_test MATCHES "^tla_CscSessions")
    set_property(TEST ${a4_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a4pathsdb" "A4_PATHS_DB=a4pathsdb")
    set_tests_properties(${a4_test} PROPERTIES FIXTURES_REQUIRED A4_PATHS_DB RESOURCE_LOCK A4_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A8 (docs/tla/CBRD-27430-A8 in the tooling repository): an allocation from a client AREA that cannot
# grow, and whose transaction its failure callback may abort. The server is booted in-process (SERVER_MODE) on a
# database of the test's own; the threads are session threads with a registered client, a thread in a bracket with
# none, and a worker, and they allocate from an area of the test's own.
add_executable(test_fold_oom_paths test_fold_oom_paths.cpp)
target_link_libraries(test_fold_oom_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_fold_oom_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_fold_oom_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_fold_oom_paths CBRD-27430-A8)

add_test(NAME tla_a8_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a8pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" a8pathsdb)
set_tests_properties(tla_a8_setup_db PROPERTIES FIXTURES_SETUP A8_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A8")
add_test(NAME tla_a8_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a8pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a8pathsdb)
set_tests_properties(tla_a8_cleanup_db PROPERTIES FIXTURES_CLEANUP A8_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A8")
get_property(a8_tests DIRECTORY PROPERTY TESTS)
foreach(a8_test IN LISTS a8_tests)
  if(a8_test MATCHES "^tla_FoldOom")
    set_property(TEST ${a8_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a8pathsdb" "A8_PATHS_DB=a8pathsdb")
    set_tests_properties(${a8_test} PROPERTIES FIXTURES_REQUIRED A8_PATHS_DB RESOURCE_LOCK A8_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-stream (docs/tla/CBRD-27430-stream in the tooling repository), StreamOwnership: what a stream leaves
# between two requests of a connection. The server is booted in-process (SERVER_MODE) on a database of the test's
# own; the session threads serve requests the test writes on a socket pair with the request frame of their loop.
add_executable(test_stream_ownership_paths test_stream_ownership_paths.cpp)
target_link_libraries(test_stream_ownership_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_stream_ownership_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_stream_ownership_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_stream_ownership_paths CBRD-27430-stream StreamOwnership)

add_test(NAME tla_so_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sopathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" sopathsdb)
set_tests_properties(tla_so_setup_db PROPERTIES FIXTURES_SETUP SO_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-stream")
add_test(NAME tla_so_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sopathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" sopathsdb)
set_tests_properties(tla_so_cleanup_db PROPERTIES FIXTURES_CLEANUP SO_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-stream")
get_property(so_tests DIRECTORY PROPERTY TESTS)
foreach(so_test IN LISTS so_tests)
  if(so_test MATCHES "^tla_StreamOwnership")
    set_property(TEST ${so_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sopathsdb" "STREAM_PATHS_DB=sopathsdb")
    set_tests_properties(${so_test} PROPERTIES FIXTURES_REQUIRED SO_PATHS_DB RESOURCE_LOCK SO_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-stream, StreamBoundary: one stream request from the request frame to its reply, parked at its steps.
add_executable(test_stream_boundary_paths test_stream_boundary_paths.cpp)
target_link_libraries(test_stream_boundary_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_stream_boundary_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_stream_boundary_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_stream_boundary_paths CBRD-27430-stream StreamBoundary)

add_test(NAME tla_sb_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sbpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" sbpathsdb)
set_tests_properties(tla_sb_setup_db PROPERTIES FIXTURES_SETUP SB_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-stream")
add_test(NAME tla_sb_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sbpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" sbpathsdb)
set_tests_properties(tla_sb_cleanup_db PROPERTIES FIXTURES_CLEANUP SB_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-stream")
get_property(sb_tests DIRECTORY PROPERTY TESTS)
foreach(sb_test IN LISTS sb_tests)
  if(sb_test MATCHES "^tla_StreamBoundary")
    set_property(TEST ${sb_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sbpathsdb" "STREAM_PATHS_DB=sbpathsdb")
    set_tests_properties(${sb_test} PROPERTIES FIXTURES_REQUIRED SB_PATHS_DB RESOURCE_LOCK SB_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A6 (docs/tla/CBRD-27430-A6 in the tooling repository): a REVOKE, a grantee's prepared statement on the
# class and a DROP of a class with a grant. The server is booted in-process (SERVER_MODE) on a database of the
# test's own; the revoker, the grantees and the dropper are session threads with a registered client.
add_executable(test_revoke_recompile_paths test_revoke_recompile_paths.cpp)
target_link_libraries(test_revoke_recompile_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_revoke_recompile_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_revoke_recompile_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_revoke_recompile_paths CBRD-27430-A6)

add_test(NAME tla_a6_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a6pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" a6pathsdb)
set_tests_properties(tla_a6_setup_db PROPERTIES FIXTURES_SETUP A6_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A6")
add_test(NAME tla_a6_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a6pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a6pathsdb)
set_tests_properties(tla_a6_cleanup_db PROPERTIES FIXTURES_CLEANUP A6_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A6")
get_property(a6_tests DIRECTORY PROPERTY TESTS)
foreach(a6_test IN LISTS a6_tests)
  if(a6_test MATCHES "^tla_RevokeRecompile")
    set_property(TEST ${a6_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a6pathsdb" "A6_PATHS_DB=a6pathsdb")
    set_tests_properties(${a6_test} PROPERTIES FIXTURES_REQUIRED A6_PATHS_DB RESOURCE_LOCK A6_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A5 (docs/tla/CBRD-27430-A5 in the tooling repository): the system parameters and the client state of
# sessions, on the life of their client contexts (the driver of CBRD-27430-A4). The server is booted in-process
# (SERVER_MODE) on a database of the test's own, which has a user who is no DBA.
add_executable(test_csc_params_paths test_csc_params_paths.cpp)
target_link_libraries(test_csc_params_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_csc_params_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_csc_params_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_csc_params_paths CBRD-27430-A5)

add_test(NAME tla_a5_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a5pathsdb" "PATH=$ENV{PATH}"
    bash -c "bash '${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh' a5pathsdb && csql -S -u dba a5pathsdb -c 'CREATE USER a5n'")
set_tests_properties(tla_a5_setup_db PROPERTIES FIXTURES_SETUP A5_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A5")
add_test(NAME tla_a5_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a5pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a5pathsdb)
set_tests_properties(tla_a5_cleanup_db PROPERTIES FIXTURES_CLEANUP A5_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A5")
get_property(a5_tests DIRECTORY PROPERTY TESTS)
foreach(a5_test IN LISTS a5_tests)
  if(a5_test MATCHES "^tla_CscParams")
    set_property(TEST ${a5_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a5pathsdb" "A5_PATHS_DB=a5pathsdb")
    set_tests_properties(${a5_test} PROPERTIES FIXTURES_REQUIRED A5_PATHS_DB RESOURCE_LOCK A5_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-A7 (docs/tla/CBRD-27430-A7 in the tooling repository): the callbacks of a stored routine in a folded
# session, on the life of the sessions' client contexts (the driver of CBRD-27430-A4). The paths are those of
# MethodFoldPaths (one op per dispatch) and of the recorded runs. The server is booted in-process (SERVER_MODE) on a
# database of the test's own; the session's thread plays the PL executor.
add_executable(test_method_fold_paths test_method_fold_paths.cpp)
target_link_libraries(test_method_fold_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_method_fold_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_method_fold_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_method_fold_paths CBRD-27430-A7)

add_test(NAME tla_a7_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a7pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" a7pathsdb)
set_tests_properties(tla_a7_setup_db PROPERTIES FIXTURES_SETUP A7_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A7")
add_test(NAME tla_a7_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a7pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" a7pathsdb)
set_tests_properties(tla_a7_cleanup_db PROPERTIES FIXTURES_CLEANUP A7_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-A7")
get_property(a7_tests DIRECTORY PROPERTY TESTS)
foreach(a7_test IN LISTS a7_tests)
  if(a7_test MATCHES "^tla_MethodFold")
    set_property(TEST ${a7_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/a7pathsdb" "A7_PATHS_DB=a7pathsdb")
    set_tests_properties(${a7_test} PROPERTIES FIXTURES_REQUIRED A7_PATHS_DB RESOURCE_LOCK A7_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-U1 (docs/tla/CBRD-27430-U1 in the tooling repository): the server's flashback session when its owner can
# be a thin command tool's session (FoldOwner), and the tde key file of tde utilities in sessions and a backup
# (TdeKeys). The server is booted in-process (SERVER_MODE) on a database of the test's own.
add_executable(test_u1_paths test_u1_paths.cpp)
target_link_libraries(test_u1_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_u1_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_u1_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_u1_paths CBRD-27430-U1)

add_test(NAME tla_u1_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u1pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" u1pathsdb)
set_tests_properties(tla_u1_setup_db PROPERTIES FIXTURES_SETUP U1_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U1")
add_test(NAME tla_u1_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u1pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" u1pathsdb)
set_tests_properties(tla_u1_cleanup_db PROPERTIES FIXTURES_CLEANUP U1_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U1")
get_property(u1_tests DIRECTORY PROPERTY TESTS)
foreach(u1_test IN LISTS u1_tests)
  if(u1_test MATCHES "^tla_(FoldOwner|TdeKeys)")
    set_property(TEST ${u1_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u1pathsdb" "U1_PATHS_DB=u1pathsdb")
    set_tests_properties(${u1_test} PROPERTIES FIXTURES_REQUIRED U1_PATHS_DB RESOURCE_LOCK U1_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-U2 (docs/tla/CBRD-27430-U2 in the tooling repository): unloaddb's extractor and writer threads inside the
# server. The server is booted in-process (SERVER_MODE) on a database of the test's own; the session thread boots the
# in-process client and runs an unloaddb request, whose threads are the server threads process_class () creates.
add_executable(test_unload_lend_paths test_unload_lend_paths.cpp)
target_link_libraries(test_unload_lend_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_unload_lend_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_unload_lend_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_unload_lend_paths CBRD-27430-U2 UnloadLend)

# UnloadFetch: the fetcher pool of -t (CBRD-28240) on the same database: the session thread's unloaddb request with
# the threads of N fetchers, whose fetcher and extractor threads become actors at their first sites.
add_executable(test_unload_fetch_paths test_unload_fetch_paths.cpp)
target_link_libraries(test_unload_fetch_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_unload_fetch_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_unload_fetch_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_unload_fetch_paths CBRD-27430-U2 UnloadFetch)

add_test(NAME tla_u2_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u2pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" u2pathsdb)
set_tests_properties(tla_u2_setup_db PROPERTIES FIXTURES_SETUP U2_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U2")
add_test(NAME tla_u2_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u2pathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" u2pathsdb)
set_tests_properties(tla_u2_cleanup_db PROPERTIES FIXTURES_CLEANUP U2_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-U2")
get_property(u2_tests DIRECTORY PROPERTY TESTS)
foreach(u2_test IN LISTS u2_tests)
  if(u2_test MATCHES "^tla_Unload(Lend|Fetch)")
    set_property(TEST ${u2_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/u2pathsdb" "U2_PATHS_DB=u2pathsdb")
    set_tests_properties(${u2_test} PROPERTIES FIXTURES_REQUIRED U2_PATHS_DB RESOURCE_LOCK U2_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-files ToolFiles (docs/tla/CBRD-27430-files in the tooling repository): the session's connection of a
# remote unloaddb, shared by the session's thread and the writer thread for the file operations of the tool's host.
# The server is booted in-process (SERVER_MODE) on a database of the test's own; the session thread serves the thin
# tool's request on one end of a socket pair, the test is the tool on the other.
add_executable(test_tool_files_paths test_tool_files_paths.cpp)
target_link_libraries(test_tool_files_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_tool_files_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_tool_files_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_tool_files_paths CBRD-27430-files ToolFiles)

add_test(NAME tla_tf_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tfpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" tfpathsdb)
set_tests_properties(tla_tf_setup_db PROPERTIES FIXTURES_SETUP TF_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-files")
add_test(NAME tla_tf_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tfpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" tfpathsdb)
set_tests_properties(tla_tf_cleanup_db PROPERTIES FIXTURES_CLEANUP TF_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-files")
get_property(tf_tests DIRECTORY PROPERTY TESTS)
foreach(tf_test IN LISTS tf_tests)
  if(tf_test MATCHES "^tla_ToolFiles")
    set_property(TEST ${tf_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tfpathsdb" "TF_PATHS_DB=tfpathsdb")
    set_tests_properties(${tf_test} PROPERTIES FIXTURES_REQUIRED TF_PATHS_DB RESOURCE_LOCK TF_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-remote (docs/tla/CBRD-27430-remote in the tooling repository), MasterAdopt: a socket cub_master hands
# over, from its transfer to the end of the session adopted from it, against the server's stop. The server is booted
# in-process (SERVER_MODE) on a database of the test's own, the adoption manager's own channel and session threads are
# the model's processes and the test is cub_master and the tool.
# AdmissionPush runs the broker's side of the channel in this binary too (broker_direct.cpp and what it calls)
set(TLA_PATHS_BROKER_SOURCES
  ${CMAKE_SOURCE_DIR}/src/broker/broker_direct.cpp
  ${CMAKE_SOURCE_DIR}/src/broker/broker_max_heap.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_filename.c)
set_source_files_properties(${TLA_PATHS_BROKER_SOURCES} PROPERTIES LANGUAGE CXX COMPILE_DEFINITIONS "CAS_BROKER;ASYNC_MODE")
add_executable(test_master_adopt_paths test_master_adopt_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_master_adopt_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_master_adopt_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_master_adopt_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_master_adopt_paths CBRD-27430-remote MasterAdopt)
# RemoteChannel: what the first frame of a remote channel may do, the same binary with the tool's session made first
tla_path_items(test_master_adopt_paths CBRD-27430-remote RemoteChannel)
# RemoteAdmit: which connection becomes a session and which utility request it may run; the same binary, on users the
# fixture makes (DBA with a password, a DBA group member without one, a user outside the group) and a table an unload
# finds
tla_path_items(test_master_adopt_paths CBRD-27430-remote RemoteAdmit)
tla_path_items(test_master_adopt_paths CBRD-27430-admission AdmissionPush)
tla_path_items(test_master_adopt_paths CBRD-27430-B3 HaGate)
tla_path_items(test_master_adopt_paths CBRD-27430-B1a Handoff)
tla_path_items(test_master_adopt_paths CBRD-27430-B1b AutoSession)
# ReadAhead (#726): the read-ahead of a folded session's read_buffer (), the same binary
tla_path_items(test_master_adopt_paths CBRD-27430-readahead ReadAhead)
# HaNotice (I12): the HA idle close, the server's verdict after the broker's ack, AUTO and ON sessions
tla_path_items(test_master_adopt_paths CBRD-27430-I12 HaNotice)

add_test(NAME tla_remote_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/remotepathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" remotepathsdb)
set_tests_properties(tla_remote_setup_db PROPERTIES FIXTURES_SETUP REMOTE_PATHS_DB_BASE
  TIMEOUT 60 LABELS "tla;CBRD-27430-remote")
add_test(NAME tla_remote_users
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/remotepathsdb" "PATH=$ENV{PATH}"
    csql -S -u dba -c "CREATE USER r705dban GROUPS dba; CREATE USER r705pub PASSWORD 'r705pw'; CREATE TABLE r705t (a INT); INSERT INTO r705t VALUES (705); CREATE TABLE b3t (a INT); CREATE SERIAL b3s; CREATE TABLE r712pt (a INT); ALTER TABLE r712pt OWNER TO r705pub; ALTER USER dba PASSWORD 'r705pw'"
    remotepathsdb)
set_tests_properties(tla_remote_users PROPERTIES FIXTURES_SETUP REMOTE_PATHS_DB FIXTURES_REQUIRED REMOTE_PATHS_DB_BASE
  TIMEOUT 60 LABELS "tla;CBRD-27430-remote")
add_test(NAME tla_remote_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/remotepathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" remotepathsdb)
set_tests_properties(tla_remote_cleanup_db PROPERTIES FIXTURES_CLEANUP REMOTE_PATHS_DB_BASE
  TIMEOUT 60 LABELS "tla;CBRD-27430-remote")
get_property(remote_tests DIRECTORY PROPERTY TESTS)
foreach(remote_test IN LISTS remote_tests)
  if(remote_test MATCHES "^tla_(MasterAdopt|RemoteChannel|RemoteAdmit|AdmissionPush|HaGate|Handoff|AutoSession|HaNotice|ReadAhead)")
    set_property(TEST ${remote_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/remotepathsdb" "REMOTE_PATHS_DB=remotepathsdb")
    # both fixtures: with the users step's alone, ctest may drop the database once that step is done
    set_tests_properties(${remote_test} PROPERTIES FIXTURES_REQUIRED "REMOTE_PATHS_DB;REMOTE_PATHS_DB_BASE"
      RESOURCE_LOCK REMOTE_PATHS_DB_BOOT)
  endif()
  # RemoteChannel's seats are max_clients alone: no DBA reserve (CBRD-27430-reserve models that one)
  if(remote_test MATCHES "^tla_RemoteChannel")
    set_property(TEST ${remote_test} APPEND PROPERTY ENVIRONMENT "CUBRID_RESERVED_DBA_CLIENTS=0")
  endif()
endforeach()

# CBRD-27430-status (docs/tla/CBRD-27430-status in the tooling repository), StatusRows: the row a session publishes,
# the server's scan of the rows and the broker's paged listing of 'cubrid broker status'. The server is booted
# in-process (SERVER_MODE) on a database of the test's own; the broker's side runs in this binary too.
add_executable(test_status_rows_paths test_status_rows_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_status_rows_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_status_rows_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_status_rows_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_status_rows_paths CBRD-27430-status StatusRows)

# CBRD-27430-status, MonitorTotals (docs/tla/CBRD-27430-status in the tooling repository): cumulative broker monitor
# totals under direct_handoff (publish_stats at retire, __atomic_add_fetch into brd_num_*, FIFO barrier before load).
set(TLA_PATHS_MONITOR_SOURCES
  ${CMAKE_SOURCE_DIR}/src/broker/broker_monitor.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_config.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_shm.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_error.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_process_size.c
  ${CMAKE_SOURCE_DIR}/src/broker/broker_process_info.c
  ${CMAKE_SOURCE_DIR}/src/broker/shard_metadata.c
  ${CMAKE_SOURCE_DIR}/src/broker/shard_shm.c)
set_source_files_properties(${TLA_PATHS_MONITOR_SOURCES} PROPERTIES LANGUAGE CXX COMPILE_DEFINITIONS "CAS_BROKER;ASYNC_MODE")
set_source_files_properties(${CMAKE_SOURCE_DIR}/src/broker/broker_monitor.c PROPERTIES COMPILE_DEFINITIONS "CAS_BROKER;ASYNC_MODE;main=cub_broker_monitor_main")
add_executable(test_monitor_totals_paths test_monitor_totals_paths.cpp ${TLA_PATHS_BROKER_SOURCES} ${TLA_PATHS_MONITOR_SOURCES})
target_link_libraries(test_monitor_totals_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_monitor_totals_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_monitor_totals_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_monitor_totals_paths CBRD-27430-status MonitorTotals)

# CBRD-27430-status, FnStatusProbe (cbrd_23633): fn_status lifecycle published for ST status probes.
add_executable(test_fn_status_probe_paths test_fn_status_probe_paths.cpp)
target_link_libraries(test_fn_status_probe_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_fn_status_probe_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_fn_status_probe_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_fn_status_probe_paths CBRD-27430-status FnStatusProbe)

# CBRD-27430-qr-shared, QrShared (docs/tla/CBRD-27430-qr-shared in the tooling repository): process-global
# qr_shared_head list (refcnt, stale generation ordering, shared fail_streak and disable state).
add_executable(test_qr_shared_paths test_qr_shared_paths.cpp)
target_link_libraries(test_qr_shared_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_qr_shared_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_qr_shared_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_qr_shared_paths CBRD-27430-qr-shared QrShared)

add_test(NAME tla_status_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/stpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" stpdb)
set_tests_properties(tla_status_setup_db PROPERTIES FIXTURES_SETUP STATUS_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-status")
add_test(NAME tla_status_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/stpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" stpdb)
set_tests_properties(tla_status_cleanup_db PROPERTIES FIXTURES_CLEANUP STATUS_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-status")
get_property(status_tests DIRECTORY PROPERTY TESTS)
foreach(status_test IN LISTS status_tests)
  if(status_test MATCHES "^tla_StatusRows")
    set_property(TEST ${status_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/stpdb" "STATUS_PATHS_DB=stpdb")
    set_tests_properties(${status_test} PROPERTIES FIXTURES_REQUIRED STATUS_PATHS_DB RESOURCE_LOCK STATUS_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-I10, CrashBlock (docs/tla/CBRD-27430-I10 in the tooling repository): a fault of a session thread in the
# client half writes a line of its statement into the crash block record before the default action; a boot refuses
# the statements with Th lines of its build.
add_executable(test_crash_block_paths test_crash_block_paths.cpp)
target_link_libraries(test_crash_block_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_crash_block_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_crash_block_paths PRIVATE ${TEST_INCLUDES})
tla_path_items(test_crash_block_paths CBRD-27430-I10 CrashBlock)

# CBRD-27430-I9, CrashSql (docs/tla/CBRD-27430-I9 in the tooling repository): the statements a session shows the crash
# handler, in this process with no server (the slot list is a global of libcubrid)
add_executable(test_crash_sql_paths test_crash_sql_paths.cpp)
target_link_libraries(test_crash_sql_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_crash_sql_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_crash_sql_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_crash_sql_paths CBRD-27430-I9 CrashSql)

# CBRD-27430-I9, LogUnit: which sessions of a broker write the SQL log. The server is booted in-process (SERVER_MODE) on
# a database of the test's own; the broker's side runs in this binary too.
add_executable(test_log_unit_paths test_log_unit_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_log_unit_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_log_unit_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_log_unit_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_log_unit_paths CBRD-27430-I9 LogUnit)

add_test(NAME tla_logunit_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lupdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" lupdb)
set_tests_properties(tla_logunit_setup_db PROPERTIES FIXTURES_SETUP LOG_UNIT_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-I9")
add_test(NAME tla_logunit_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lupdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" lupdb)
set_tests_properties(tla_logunit_cleanup_db PROPERTIES FIXTURES_CLEANUP LOG_UNIT_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-I9")
get_property(logunit_tests DIRECTORY PROPERTY TESTS)
foreach(logunit_test IN LISTS logunit_tests)
  if(logunit_test MATCHES "^tla_LogUnit")
    set_property(TEST ${logunit_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lupdb" "LOG_UNIT_PATHS_DB=lupdb")
    set_tests_properties(${logunit_test} PROPERTIES FIXTURES_REQUIRED LOG_UNIT_PATHS_DB RESOURCE_LOCK LOG_UNIT_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-B2, LogLease: the index of a session's SQL log files. Each server process of the model is a child process
# of the test with its session threads; no server is booted
add_executable(test_log_lease_paths test_log_lease_paths.cpp)
target_link_libraries(test_log_lease_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_log_lease_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_log_lease_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_log_lease_paths CBRD-27430-B2 LogLease)

# LogLease loads the system parameters of the unit install (its cubrid.conf), whoever runs ctest
get_property(b2_tests DIRECTORY PROPERTY TESTS)
foreach(b2_test IN LISTS b2_tests)
  if(b2_test MATCHES "^tla_LogLease")
    set_property(TEST ${b2_test} APPEND PROPERTY ENVIRONMENT "CUBRID=$ENV{CUBRID}")
  endif()
endforeach()

# CBRD-27430-B2, StatsKill: a session's row, the reader of the rows and the administrative kill, against the
# session's cleanup. The server is booted in-process on a database of the test's own; the broker's side runs in this
# binary too.
add_executable(test_stats_kill_paths test_stats_kill_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_stats_kill_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_stats_kill_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_stats_kill_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_stats_kill_paths CBRD-27430-B2 StatsKill)

add_test(NAME tla_statskill_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/skpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" skpdb)
set_tests_properties(tla_statskill_setup_db PROPERTIES FIXTURES_SETUP STATS_KILL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
add_test(NAME tla_statskill_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/skpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" skpdb)
set_tests_properties(tla_statskill_cleanup_db PROPERTIES FIXTURES_CLEANUP STATS_KILL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
get_property(statskill_tests DIRECTORY PROPERTY TESTS)
foreach(statskill_test IN LISTS statskill_tests)
  if(statskill_test MATCHES "^tla_StatsKill")
    set_property(TEST ${statskill_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/skpdb" "STATS_KILL_PATHS_DB=skpdb")
    set_tests_properties(${statskill_test} PROPERTIES FIXTURES_REQUIRED STATS_KILL_PATHS_DB
      RESOURCE_LOCK STATS_KILL_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-B2, ConfigPush: a broker's conf reaching its sessions (HANDOFF and SESSION_CONFIG), the server's latest
# conf and the session's take. The server is booted in-process on a database of the test's own; the broker's side
# runs in this binary too.
add_executable(test_config_push_paths test_config_push_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_config_push_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_config_push_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_config_push_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_config_push_paths CBRD-27430-B2 ConfigPush)

add_test(NAME tla_configpush_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cfpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" cfpdb)
set_tests_properties(tla_configpush_setup_db PROPERTIES FIXTURES_SETUP CONFIG_PUSH_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
add_test(NAME tla_configpush_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cfpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" cfpdb)
set_tests_properties(tla_configpush_cleanup_db PROPERTIES FIXTURES_CLEANUP CONFIG_PUSH_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
get_property(configpush_tests DIRECTORY PROPERTY TESTS)
foreach(configpush_test IN LISTS configpush_tests)
  if(configpush_test MATCHES "^tla_ConfigPush")
    set_property(TEST ${configpush_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cfpdb" "CONFIG_PUSH_PATHS_DB=cfpdb")
    set_tests_properties(${configpush_test} PROPERTIES FIXTURES_REQUIRED CONFIG_PUSH_PATHS_DB
      RESOURCE_LOCK CONFIG_PUSH_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-B2, SslAck: when the broker answers a driver's connect (the ack of a cleartext driver at its park, of an
# SSL driver once a server has its connection). The server is booted in-process on a database of the test's own; the
# broker's side runs in this binary too.
add_executable(test_ssl_ack_paths test_ssl_ack_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_ssl_ack_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_ssl_ack_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_ssl_ack_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_ssl_ack_paths CBRD-27430-B2 SslAck)

add_test(NAME tla_sslack_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sapdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" sapdb)
set_tests_properties(tla_sslack_setup_db PROPERTIES FIXTURES_SETUP SSL_ACK_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
add_test(NAME tla_sslack_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sapdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" sapdb)
set_tests_properties(tla_sslack_cleanup_db PROPERTIES FIXTURES_CLEANUP SSL_ACK_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B2")
get_property(sslack_tests DIRECTORY PROPERTY TESTS)
foreach(sslack_test IN LISTS sslack_tests)
  if(sslack_test MATCHES "^tla_SslAck")
    set_property(TEST ${sslack_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/sapdb" "SSL_ACK_PATHS_DB=sapdb")
    set_tests_properties(${sslack_test} PROPERTIES FIXTURES_REQUIRED SSL_ACK_PATHS_DB RESOURCE_LOCK SSL_ACK_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-B5, DirectConnectFd: the descriptor of a local tool's DIRECT_CONNECT from the accept to the session's end,
# against the server's stop. The server is booted in-process on a database of the test's own.
add_executable(test_direct_fd_paths test_direct_fd_paths.cpp)
target_link_libraries(test_direct_fd_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_direct_fd_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_direct_fd_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_direct_fd_paths CBRD-27430-B5 DirectConnectFd)

add_test(NAME tla_directfd_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dfpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" dfpdb)
set_tests_properties(tla_directfd_setup_db PROPERTIES FIXTURES_SETUP DIRECT_FD_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B5")
add_test(NAME tla_directfd_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dfpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" dfpdb)
set_tests_properties(tla_directfd_cleanup_db PROPERTIES FIXTURES_CLEANUP DIRECT_FD_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B5")
get_property(directfd_tests DIRECTORY PROPERTY TESTS)
foreach(directfd_test IN LISTS directfd_tests)
  if(directfd_test MATCHES "^tla_DirectConnectFd")
    set_property(TEST ${directfd_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dfpdb" "DIRECT_FD_PATHS_DB=dfpdb")
    set_tests_properties(${directfd_test} PROPERTIES FIXTURES_REQUIRED DIRECT_FD_PATHS_DB RESOURCE_LOCK DIRECT_FD_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-B5, ThinCancel from the server's side: a direct session of the server in the test's process, the test as
# the tool. The tool's own mutants (no_drain, clear_on_partial) are test_thin_cancel_client_paths' items.
add_executable(test_thin_cancel_paths test_thin_cancel_paths.cpp)
target_link_libraries(test_thin_cancel_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_thin_cancel_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_thin_cancel_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_thin_cancel_paths CBRD-27430-B5 ThinCancel tla_ "[.]mutant-(no-drain|clear-on-partial)$")

add_test(NAME tla_thincancel_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tcpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" tcpdb)
set_tests_properties(tla_thincancel_setup_db PROPERTIES FIXTURES_SETUP THIN_CANCEL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B5")
add_test(NAME tla_thincancel_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tcpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" tcpdb)
set_tests_properties(tla_thincancel_cleanup_db PROPERTIES FIXTURES_CLEANUP THIN_CANCEL_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B5")

# ThinCancel from the tool's side: csql_wire.c built as in the csql executable, the test as the server. Only the thin
# csql's paths; the server's mutants, the recorded rejects and a KILL QUERY's paths are test_thin_cancel_paths' items.
set(TLA_PATHS_THIN_CSQL_SOURCES
  ${CMAKE_SOURCE_DIR}/src/executables/csql.c
  ${CMAKE_SOURCE_DIR}/src/executables/csql_session.c
  ${CMAKE_SOURCE_DIR}/src/executables/csql_support.c
  ${CMAKE_SOURCE_DIR}/src/executables/csql_wire.c)
set_source_files_properties(${TLA_PATHS_THIN_CSQL_SOURCES} PROPERTIES LANGUAGE CXX)
add_executable(test_thin_cancel_client_paths test_thin_cancel_client_paths.cpp ${TLA_PATHS_THIN_CSQL_SOURCES})
target_link_libraries(test_thin_cancel_client_paths PRIVATE ${EP_LIBS} cubridcommon GTest::gtest)
target_compile_definitions(test_thin_cancel_client_paths PRIVATE ${COMMON_DEFS} CSQL_THIN)
target_include_directories(test_thin_cancel_client_paths PRIVATE ${TEST_INCLUDES} ${EP_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_thin_cancel_client_paths CBRD-27430-B5 ThinCancel tla_client_
  "[.](mutant-(ack-no-upload|clear-always|driver-no-sid-check|exec-only|no-keep|no-sid-check)|witness-(abort-clear|idle-ack|kill-hit|late-kept|upload-hit|trace-upload-[a-z]+)|reject-[a-z-]+)$")

get_property(thincancel_tests DIRECTORY PROPERTY TESTS)
foreach(thincancel_test IN LISTS thincancel_tests)
  if(thincancel_test MATCHES "^tla_ThinCancel")
    set_property(TEST ${thincancel_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tcpdb" "THIN_CANCEL_PATHS_DB=tcpdb")
    set_tests_properties(${thincancel_test} PROPERTIES FIXTURES_REQUIRED THIN_CANCEL_PATHS_DB RESOURCE_LOCK THIN_CANCEL_PATHS_DB_BOOT)
  elseif(thincancel_test MATCHES "^tla_client_ThinCancel")
    set_property(TEST ${thincancel_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/tcc")
  endif()
endforeach()

# CBRD-27430-B4, TokenTable: the broker's token table and slot count over two databases, the broker's code in the test
# process and each database's server a stub of the test on its adoption socket.
add_executable(test_token_table_paths test_token_table_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_token_table_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_token_table_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_token_table_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

# a recorded run of a planted build (witness-trace-*-mutant) checks the mutant's model: no item
tla_path_items(test_token_table_paths CBRD-27430-B4 TokenTable tla_ "Trace[.]witness-trace-[a-z]+-mutant$")

# CBRD-27430-isolation, Dispatch (docs/tla/CBRD-27430-isolation in the tooling repository): a stalled server holds up
# only its own database's connections; the broker's code in the test process, each database's server a stub of the
# test on its adoption socket that answers only at the path's Reply.
add_executable(test_dispatch_paths test_dispatch_paths.cpp ${TLA_PATHS_BROKER_SOURCES})
target_link_libraries(test_dispatch_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_dispatch_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_dispatch_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_dispatch_paths CBRD-27430-isolation Dispatch)
get_property(tokentable_tests DIRECTORY PROPERTY TESTS)
foreach(tokentable_test IN LISTS tokentable_tests)
  if(tokentable_test MATCHES "^tla_TokenTable")
    set_property(TEST ${tokentable_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/ttp")
  endif()
endforeach()

# CBRD-27430-B4, DomainCache: the domain lists of the sessions of one server, each a direct session of a thin csql
# of the server in the test's process.
add_executable(test_domain_cache_paths test_domain_cache_paths.cpp)
target_link_libraries(test_domain_cache_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_domain_cache_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_domain_cache_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

# a recorded run of a planted build (witness-trace-*-mutant) checks the mutant's model: no item
tla_path_items(test_domain_cache_paths CBRD-27430-B4 DomainCache tla_ "Trace[.]witness-trace-[a-z]+-mutant$")

add_test(NAME tla_domaincache_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dcpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" dcpdb)
set_tests_properties(tla_domaincache_setup_db PROPERTIES FIXTURES_SETUP DOMAIN_CACHE_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B4")
add_test(NAME tla_domaincache_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dcpdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" dcpdb)
set_tests_properties(tla_domaincache_cleanup_db PROPERTIES FIXTURES_CLEANUP DOMAIN_CACHE_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-B4")
get_property(domaincache_tests DIRECTORY PROPERTY TESTS)
foreach(domaincache_test IN LISTS domaincache_tests)
  if(domaincache_test MATCHES "^tla_DomainCache")
    set_property(TEST ${domaincache_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/dcpdb" "DOMAIN_CACHE_PATHS_DB=dcpdb")
    set_tests_properties(${domaincache_test} PROPERTIES FIXTURES_REQUIRED DOMAIN_CACHE_PATHS_DB RESOURCE_LOCK DOMAIN_CACHE_PATHS_DB_BOOT)
  endif()
endforeach()

# A server runs an applier for every HA peer: what the applylogdb process kept in its functions' statics is the
# applier's run. Two runs take turns through log_applier.c's functions (#712): plain tests, no spec.
add_executable(test_applier_runs test_applier_runs.cpp)
target_link_libraries(test_applier_runs PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_applier_runs PRIVATE ${COMMON_DEFS} SERVER_MODE
  APPLIER_RUNS_DIR="${CMAKE_CURRENT_BINARY_DIR}/applier_runs")
target_include_directories(test_applier_runs PRIVATE ${TEST_INCLUDES})
foreach(test ArchiveHeaderOfEachApplier DelayHistoryOfEachApplier)
  foreach(variant "" "_mc")
    add_test(NAME tla_applier_runs.${test}${variant} COMMAND test_applier_runs --gtest_filter=ApplierRuns.${test})
    # the variants of a test write and remove the same files under APPLIER_RUNS_DIR
    set_tests_properties(tla_applier_runs.${test}${variant} PROPERTIES TIMEOUT 30 LABELS "tla;applier_runs"
      RESOURCE_LOCK APPLIER_RUNS_DIR)
    if(variant STREQUAL "_mc")
      set_tests_properties(tla_applier_runs.${test}${variant} PROPERTIES ENVIRONMENT "MALLOC_CHECK_=3;MALLOC_PERTURB_=165")
    endif()
  endforeach()
endforeach()

# CBRD-27430-logwr-stop, LogwrStop (docs/tla/CBRD-27430-logwr-stop in the tooling repository): the two phases of the
# server's stop of the adopted sessions against a session serving a peer's log receiver, its request's hangup watch,
# a log flush and another session's request. The server is booted in-process with the adoption manager; the test is
# the receiver and the other session's driver.
add_executable(test_logwr_stop_paths test_logwr_stop_paths.cpp)
target_link_libraries(test_logwr_stop_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_logwr_stop_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_logwr_stop_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_logwr_stop_paths CBRD-27430-logwr-stop LogwrStop)

add_test(NAME tla_logwrstop_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lwspdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" lwspdb)
set_tests_properties(tla_logwrstop_setup_db PROPERTIES FIXTURES_SETUP LOGWR_STOP_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-logwr-stop")
add_test(NAME tla_logwrstop_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lwspdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" lwspdb)
set_tests_properties(tla_logwrstop_cleanup_db PROPERTIES FIXTURES_CLEANUP LOGWR_STOP_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-logwr-stop")
get_property(logwrstop_tests DIRECTORY PROPERTY TESTS)
foreach(logwrstop_test IN LISTS logwrstop_tests)
  if(logwrstop_test MATCHES "^tla_LogwrStop")
    set_property(TEST ${logwrstop_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lwspdb" "LOGWR_STOP_PATHS_DB=lwspdb")
    set_tests_properties(${logwrstop_test} PROPERTIES FIXTURES_REQUIRED LOGWR_STOP_PATHS_DB RESOURCE_LOCK LOGWR_STOP_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-reserve, DbaReserve (docs/tla/CBRD-27430-reserve in the tooling repository): the seats of a fold server
# and the DBA reserve among them (#671). Every action is one css_Conn_rule_lock section: the test's thread takes them
# in the path's order, no database, no server boot.
add_executable(test_dba_reserve_paths test_dba_reserve_paths.cpp)
target_link_libraries(test_dba_reserve_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_dba_reserve_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_dba_reserve_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_dba_reserve_paths CBRD-27430-reserve)

# CBRD-27430-cdc, CdcSession (docs/tla/CBRD-27430-cdc in the tooling repository): which fold session owns the server's
# CDC session and how a START of another session takes it over (#719). The server is booted in-process (SERVER_MODE)
# with supplemental_log on, on a database of the test's own; the sessions are actor threads that call cdc_request ().
add_executable(test_cdc_session_paths test_cdc_session_paths.cpp)
target_link_libraries(test_cdc_session_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_cdc_session_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_cdc_session_paths PRIVATE ${TEST_INCLUDES})

# witness-end-by-id-ends-owner is a behavior of the mutant end_by_id (develop's START): the code has no such step
tla_path_items(test_cdc_session_paths CBRD-27430-cdc "" tla_ "[.]witness-end-by-id-ends-owner$")

add_test(NAME tla_cdc_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cdcpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" cdcpathsdb)
set_tests_properties(tla_cdc_setup_db PROPERTIES FIXTURES_SETUP CDC_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-cdc")
add_test(NAME tla_cdc_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cdcpathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" cdcpathsdb)
set_tests_properties(tla_cdc_cleanup_db PROPERTIES FIXTURES_CLEANUP CDC_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-cdc")
get_property(cdc_tests DIRECTORY PROPERTY TESTS)
foreach(cdc_test IN LISTS cdc_tests)
  if(cdc_test MATCHES "^tla_CdcSession")
    set_property(TEST ${cdc_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/cdcpathsdb" "CDC_PATHS_DB=cdcpathsdb")
    set_tests_properties(${cdc_test} PROPERTIES FIXTURES_REQUIRED CDC_PATHS_DB RESOURCE_LOCK CDC_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-I8 (docs/tla/CBRD-27430-I8 in the tooling repository), MemoryImpl: a session's memory limits (soft:
# the reclaim, hard: -1453), the retirement that drops its client context, a claim of the kept session, the session
# control daemon and the server memory limit. The server is booted in-process (SERVER_MODE) on a database of the
# test's own; each session is served by session threads that serve the requests the test writes with
# cas_process_request ().
add_executable(test_memory_paths test_memory_paths.cpp)
target_link_libraries(test_memory_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_memory_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_memory_paths PRIVATE ${TEST_INCLUDES} ${CMAKE_SOURCE_DIR}/src/broker)

tla_path_items(test_memory_paths CBRD-27430-I8 MemoryImpl)

add_test(NAME tla_i8_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/mempathsdb" "PATH=$ENV{PATH}"
    bash -c "bash '${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh' mempathsdb && csql -S -u dba mempathsdb -c 'CREATE USER u8p'")
set_tests_properties(tla_i8_setup_db PROPERTIES FIXTURES_SETUP I8_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-I8")
add_test(NAME tla_i8_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/mempathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" mempathsdb)
set_tests_properties(tla_i8_cleanup_db PROPERTIES FIXTURES_CLEANUP I8_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-I8")
get_property(i8_tests DIRECTORY PROPERTY TESTS)
foreach(i8_test IN LISTS i8_tests)
  if(i8_test MATCHES "^tla_MemoryImpl")
    set_property(TEST ${i8_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/mempathsdb" "MEM_PATHS_DB=mempathsdb")
    set_tests_properties(${i8_test} PROPERTIES FIXTURES_REQUIRED I8_PATHS_DB RESOURCE_LOCK I8_PATHS_DB_BOOT)
  endif()
endforeach()

# CBRD-27430-fp684, ClassLockFp (docs/tla/CBRD-27430-fp684 in the tooling repository): the fastpath of weak class locks
# (#684). The server is booted in-process (SERVER_MODE) on a database of the test's own; the transactions and the reader
# of the holder list are actor threads that call lock_object () and its siblings on one class.
add_executable(test_class_lock_fp_paths test_class_lock_fp_paths.cpp)
target_link_libraries(test_class_lock_fp_paths PRIVATE ${EP_LIBS} cubrid GTest::gtest)
target_compile_definitions(test_class_lock_fp_paths PRIVATE ${COMMON_DEFS} SERVER_MODE)
target_include_directories(test_class_lock_fp_paths PRIVATE ${TEST_INCLUDES})

tla_path_items(test_class_lock_fp_paths CBRD-27430-fp684)

add_test(NAME tla_lfp_setup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lfppathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/setup_isolated_db.sh" lfppathsdb)
set_tests_properties(tla_lfp_setup_db PROPERTIES FIXTURES_SETUP LFP_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-fp684")
add_test(NAME tla_lfp_cleanup_db
  COMMAND ${CMAKE_COMMAND} -E env "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lfppathsdb" "PATH=$ENV{PATH}"
    bash "${KILL_PATHS_DB_SCRIPTS}/cleanup_isolated_db.sh" lfppathsdb)
set_tests_properties(tla_lfp_cleanup_db PROPERTIES FIXTURES_CLEANUP LFP_PATHS_DB
  TIMEOUT 60 LABELS "tla;CBRD-27430-fp684")
get_property(lfp_tests DIRECTORY PROPERTY TESTS)
foreach(lfp_test IN LISTS lfp_tests)
  if(lfp_test MATCHES "^tla_ClassLockFp")
    set_property(TEST ${lfp_test} APPEND PROPERTY ENVIRONMENT
      "CUBRID=$ENV{CUBRID}" "CUBRID_DATABASES=${TLA_PATHS_DBS}/lfppathsdb" "LFP_PATHS_DB=lfppathsdb")
    set_tests_properties(${lfp_test} PROPERTIES FIXTURES_REQUIRED LFP_PATHS_DB RESOURCE_LOCK LFP_PATHS_DB_BOOT)
  endif()
endforeach()
