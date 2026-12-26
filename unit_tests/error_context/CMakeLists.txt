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

project (test_error_context)

# the error context needs nothing from the server when it is built without SERVER_MODE, so build it into the test. The
# test replaces the global operator new to fail an allocation, and defines the log function that the context calls.
set (TEST_ERROR_CONTEXT_SRC
  ${BASE_DIR}/error_context.cpp
  test_main.cpp
  test_error_context.cpp
  )

add_executable(test_error_context
  ${TEST_ERROR_CONTEXT_SRC}
  )

target_compile_definitions(test_error_context PRIVATE
  ${COMMON_DEFS}
  )

target_include_directories(test_error_context PRIVATE
  ${TEST_INCLUDES}
  )

add_dependencies(test_error_context
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  )

add_test(NAME test_error_context COMMAND test_error_context)
set_tests_properties(test_error_context PROPERTIES TIMEOUT 60)
