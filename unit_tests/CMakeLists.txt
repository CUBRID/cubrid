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

# unit tests logic:
# - all: cmake -DUNIT_TESTS=ON <path>
# - some: cmake -DUNIT_TEST_ABC=ON -DUNIT_TEST_XYZ=ON <path>

project(Test)

set(TEST_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/common)

set (TEST_INCLUDES
  ${EP_INCLUDES}
  ${TEST_COMMON_DIR}
  )

option (UNIT_TEST_MEMORY_ALLOC  "Unit testing: memory allocation")
option (UNIT_TEST_STRING_BUFFER "Unit testing: string buffer with format")
option (UNIT_TEST_LOCKFREE "Unit testing: lockfree module")
option (UNIT_TEST_LOG_PRIOR_INFLIGHT "Unit testing: in-flight window over the prior list")
option (UNIT_TEST_LOG_COMMIT_BATCH "Unit testing: commit batching window rules of the log flush daemon")
option (UNIT_TEST_THREAD "Unit testing: thread module")
option (UNIT_TEST_PACKING "Unit testing: packing")
option (UNIT_TEST_PAGE_BUFFER "Unit testing: page buffer")
option (UNIT_TEST_OBJECT_FACTORY "Unit testing: object factory")
option (UNIT_TEST_RESOURCE_TRACKER "Unit testing: resource tracker")
option (UNIT_TEST_MONITOR "Unit testing: monitor")
option (UNIT_TEST_LOADDB "Unit testing: loaddb module")
option (UNIT_TEST_MEMORY_MONITOR "Unit testing: memory monitor")
option (UNIT_TEST_MEMORY_WRAPPER "Unit testing: new and delete of the server")
option (UNIT_TEST_DOUBLE_WRITE_BUFFER "Unit testing: double write buffer")
option (UNIT_TEST_OOS "Unit testing: oos")
option (UNIT_TEST_JSON_BUILDER "Unit testing: JSON tree building for plan output")
option (UNIT_TEST_LOG_WRITESET "Unit testing: writeset collection and global commit history")
option (UNIT_TEST_LOG_APPLIER "Unit testing: log applier in-flight list, gate, pending list and queues")
option (UNIT_TEST_BESTSPACE_MAP "Unit testing: bestspace map and sector table")
option (UNIT_TEST_STREAM_SESSION "Unit testing: byte-stream transport consumer registry")
option (UNIT_TEST_RADIX_SORT "Unit testing: radix run sorter")
option (UNIT_TEST_EVAL_PROP "Unit testing: evaluation properties of operators and functions")
option (UNIT_TEST_SCOPE_EXIT "Unit testing: scope_exit guard")
option (UNIT_TEST_ALLOC_ERROR "Unit testing: allocation failure to error code helpers")
option (UNIT_TEST_BTREE_SORT_MERGE "Unit testing: merge run sorter")
option (UNIT_TEST_CONNECTION "Unit testing: connection placement")
option (UNIT_TEST_WORKER_POOL_ELASTIC "Unit testing: elastic worker pool capacity policy")
option (UNIT_TEST_SYSTEM_PARAMETER "Unit testing: server check of a system parameter change request")
option (UNIT_TEST_SYSTEM_CATALOG "Unit testing: catalog file records")
option (UNIT_TEST_3RDPARTY_ORDER_DEPS "Unit testing: how objects wait for the 3rdparty libraries")
option (UNIT_TEST_HISTOGRAM "Unit testing: histogram blob and join selectivity")
option (UNIT_TEST_UTILITY_MAP "Unit testing: functions that cub_admin loads by name")

message("  unit_tests/...")

# Catch2
include(ExternalProject)
set(CATCH2_TARGET catch2)
externalproject_add(${CATCH2_TARGET}
  GIT_REPOSITORY      https://github.com/catchorg/Catch2
  GIT_TAG             255aa5f   # https://github.com/catchorg/Catch2/releases/tag/v2.11.3
  INSTALL_COMMAND     ""
  CMAKE_CACHE_ARGS    -DCATCH_BUILD_TESTING:STRING=off
                      -DCATCH_INSTALL_DOCS:STRING=off
                      -DCATCH_INSTALL_HELPERS:STRING=off
                      -DBUILD_TESTING:STRING=off
)
set (CATCH2_DIR ${CMAKE_BINARY_DIR}/unit_tests/catch2-prefix/src/catch2)
include_directories(${CATCH2_DIR}/single_include)
list(APPEND TESTS_EXTERNAL_TARGETS ${CATCH2_TARGET})

message("   common")
add_subdirectory(common)

if (UNIT_TESTS OR UNIT_TEST_MEMORY_ALLOC)
  message("    memory_alloc")
  add_subdirectory(memory_alloc)
endif()

if (UNIT_TESTS OR UNIT_TEST_STRING_BUFFER)
  message("    string_buffer")
  add_subdirectory(string_buffer)
endif()

if (UNIT_TESTS OR UNIT_TEST_LOCKFREE)
  message("    lockfree")
  add_subdirectory(lockfree)
endif (UNIT_TESTS OR UNIT_TEST_LOCKFREE)

if (UNIT_TESTS OR UNIT_TEST_LOG_PRIOR_INFLIGHT)
  message("    log_prior_inflight")
  add_subdirectory(log_prior_inflight)
endif (UNIT_TESTS OR UNIT_TEST_LOG_PRIOR_INFLIGHT)

if (UNIT_TESTS OR UNIT_TEST_LOG_COMMIT_BATCH)
  message("    log_commit_batch")
  add_subdirectory(log_commit_batch)
endif (UNIT_TESTS OR UNIT_TEST_LOG_COMMIT_BATCH)

if (UNIT_TESTS OR UNIT_TEST_THREAD)
  message("    thread")
  add_subdirectory(thread)
endif(UNIT_TESTS OR UNIT_TEST_THREAD)

if (UNIT_TESTS OR UNIT_TEST_PACKING)
  message("    packing")
  add_subdirectory(packing)
endif(UNIT_TESTS OR UNIT_TEST_PACKING)

if (UNIT_TESTS OR UNIT_TEST_PAGE_BUFFER)
  message("    page_buffer")
  add_subdirectory(page_buffer)
endif(UNIT_TESTS OR UNIT_TEST_PAGE_BUFFER)

if (UNIT_TESTS OR UNIT_TEST_LOG_WRITESET)
  message("    writeset")
  add_subdirectory(writeset)
endif(UNIT_TESTS OR UNIT_TEST_LOG_WRITESET)

if (UNIT_TESTS OR UNIT_TEST_LOG_APPLIER)
  message("    log_applier")
  add_subdirectory(log_applier)
endif(UNIT_TESTS OR UNIT_TEST_LOG_APPLIER)

if (UNIT_TESTS OR UNIT_TEST_OBJECT_FACTORY)
  message("    object_factory")
  add_subdirectory(object_factory)
endif(UNIT_TESTS OR UNIT_TEST_OBJECT_FACTORY)

if (UNIT_TESTS OR UNIT_TEST_RESOURCE_TRACKER)
  message("    resource_tracker")
  add_subdirectory(resource_tracker)
endif(UNIT_TESTS OR UNIT_TEST_RESOURCE_TRACKER)

if (UNIT_TESTS OR UNIT_TEST_MONITOR)
  message("    monitor")
  add_subdirectory(monitor)
endif(UNIT_TESTS OR UNIT_TEST_MONITOR)

if (UNIT_TESTS OR UNIT_TEST_DOUBLE_WRITE_BUFFER)
  message("    double_write_buffer")
  add_subdirectory(double_write_buffer)
endif(UNIT_TESTS OR UNIT_TEST_DOUBLE_WRITE_BUFFER)

if (UNIT_TESTS OR UNIT_TEST_OOS)
  message("    oos")
  add_subdirectory(oos)
endif(UNIT_TESTS OR UNIT_TEST_OOS)

if (UNIT_TESTS OR UNIT_TEST_JSON_BUILDER)
  message("    json_builder")
  add_subdirectory(json_builder)
endif(UNIT_TESTS OR UNIT_TEST_JSON_BUILDER)

if (UNIT_TESTS OR UNIT_TEST_BESTSPACE_MAP)
  message("    bestspace_map")
  add_subdirectory(bestspace_map)
endif(UNIT_TESTS OR UNIT_TEST_BESTSPACE_MAP)

if (UNIT_TESTS OR UNIT_TEST_STREAM_SESSION)
  message("    stream_session")
  add_subdirectory(stream_session)
endif(UNIT_TESTS OR UNIT_TEST_STREAM_SESSION)
if (UNIT_TESTS OR UNIT_TEST_RADIX_SORT)
  message("    radix_sort")
  add_subdirectory(radix_sort)
endif(UNIT_TESTS OR UNIT_TEST_RADIX_SORT)

if (UNIT_TESTS OR UNIT_TEST_EVAL_PROP)
  message("    eval_prop")
  add_subdirectory(eval_prop)
endif(UNIT_TESTS OR UNIT_TEST_EVAL_PROP)

if (UNIT_TESTS OR UNIT_TEST_SCOPE_EXIT)
  message("    scope_exit")
  add_subdirectory(scope_exit)
endif(UNIT_TESTS OR UNIT_TEST_SCOPE_EXIT)

if (UNIT_TESTS OR UNIT_TEST_ALLOC_ERROR)
  message("    alloc_error")
  add_subdirectory(alloc_error)
endif(UNIT_TESTS OR UNIT_TEST_ALLOC_ERROR)

if (UNIT_TESTS OR UNIT_TEST_BTREE_SORT_MERGE)
  message("    btree_sort_merge")
  add_subdirectory(btree_sort_merge)
endif(UNIT_TESTS OR UNIT_TEST_BTREE_SORT_MERGE)

if (UNIT_TESTS OR UNIT_TEST_MEMORY_WRAPPER)
  message("    memory_wrapper")
  add_subdirectory(memory_wrapper)
endif(UNIT_TESTS OR UNIT_TEST_MEMORY_WRAPPER)

if (UNIT_TESTS OR UNIT_TEST_CONNECTION)
  message("    connection")
  add_subdirectory(connection)
endif(UNIT_TESTS OR UNIT_TEST_CONNECTION)
if (UNIT_TESTS OR UNIT_TEST_WORKER_POOL_ELASTIC)
  message("    worker_pool_elastic")
  add_subdirectory(worker_pool_elastic)
endif(UNIT_TESTS OR UNIT_TEST_WORKER_POOL_ELASTIC)

if (UNIT_TESTS OR UNIT_TEST_SYSTEM_PARAMETER)
  message("    system_parameter")
  add_subdirectory(system_parameter)
endif(UNIT_TESTS OR UNIT_TEST_SYSTEM_PARAMETER)

if (UNIT_TESTS OR UNIT_TEST_SYSTEM_CATALOG)
  message("    system_catalog")
  add_subdirectory(system_catalog)
endif(UNIT_TESTS OR UNIT_TEST_SYSTEM_CATALOG)

if (UNIX AND (UNIT_TESTS OR UNIT_TEST_3RDPARTY_ORDER_DEPS))
  # tests of the build itself: there is no module directory and nothing to compile
  message("    3rdparty_order_deps")
  find_package(Python3 3.7 COMPONENTS Interpreter)
  if (Python3_Interpreter_FOUND)
    add_test(NAME test_3rdparty_order_deps
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/cmake/check_3rdparty_order_deps.py
              --ninja ${CMAKE_MAKE_PROGRAM} ${CMAKE_BINARY_DIR})
    add_test(NAME test_3rdparty_order_deps_checker
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/cmake/test_check_3rdparty_order_deps.py)
    set_tests_properties(test_3rdparty_order_deps test_3rdparty_order_deps_checker PROPERTIES TIMEOUT 60)
  else ()
    message(WARNING "The 3rdparty_order_deps tests are not registered: they need Python 3.7 or newer")
  endif ()
endif (UNIX AND (UNIT_TESTS OR UNIT_TEST_3RDPARTY_ORDER_DEPS))

if (UNIT_TESTS OR UNIT_TEST_HISTOGRAM)
  message("    histogram")
  add_subdirectory(histogram)
endif(UNIT_TESTS OR UNIT_TEST_HISTOGRAM)

if (UNIT_TESTS OR UNIT_TEST_UTILITY_MAP)
  message("    utility_map")
  add_subdirectory(utility_map)
endif(UNIT_TESTS OR UNIT_TEST_UTILITY_MAP)

#[[
TODO compilation fails
if (UNIT_TESTS OR UNIT_TEST_LOADDB)
  message("    loaddb")
  add_subdirectory(loaddb)
endif(UNIT_TESTS OR UNIT_TEST_LOADDB)
]]

#[[
TODO compilation fails
if (UNIT_TESTS OR UNIT_TEST_MEMORY_MONITOR)
  message("    memory_monitor")
  add_subdirectory(memory_monitor)
endif(UNIT_TESTS OR UNIT_TEST_MEMORY_MONITOR)
]]
