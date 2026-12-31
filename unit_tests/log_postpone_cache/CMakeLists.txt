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

project (test_log_postpone_cache)

# the cache needs nothing from the server when it is built for SA_MODE, so build it into the test. The test defines what
# the cache calls: the system parameter of its size, the run of a postpone, and an operator new that can fail.
set (TEST_LOG_POSTPONE_CACHE_SRC
  ${BASE_DIR}/mem_block.cpp
  ${TRANSACTION_DIR}/log_postpone_cache.cpp
  test_main.cpp
  test_log_postpone_cache.cpp
  )

add_executable(test_log_postpone_cache
  ${TEST_LOG_POSTPONE_CACHE_SRC}
  )

target_compile_definitions(test_log_postpone_cache PRIVATE
  SA_MODE
  ${COMMON_DEFS}
  )

target_include_directories(test_log_postpone_cache PRIVATE
  ${TEST_INCLUDES}
  )

add_dependencies(test_log_postpone_cache
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  )

add_test(NAME test_log_postpone_cache COMMAND test_log_postpone_cache)
set_tests_properties(test_log_postpone_cache PROPERTIES TIMEOUT 60)
