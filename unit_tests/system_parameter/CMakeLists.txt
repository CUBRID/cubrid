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

project (test_system_parameter)

set (TEST_SYSTEM_PARAMETER_SRC
  test_main.cpp
  test_system_parameter.cpp
  test_size_time_string.cpp
  test_request_parameters.cpp
  )
SET_SOURCE_FILES_PROPERTIES(
  ${TEST_SYSTEM_PARAMETER_SRC}
  PROPERTIES LANGUAGE CXX
  )

add_executable(test_system_parameter
  ${TEST_SYSTEM_PARAMETER_SRC}
  )

add_dependencies(test_system_parameter
  ${CATCH2_TARGET}
  )

target_compile_definitions(test_system_parameter PRIVATE
  SERVER_MODE
  ${COMMON_DEFS}
  )

target_include_directories(test_system_parameter PRIVATE
  ${TEST_INCLUDES}
  ${CMAKE_SOURCE_DIR}/src/base
  ${CMAKE_SOURCE_DIR}/src/compat
  ${CMAKE_SOURCE_DIR}/src/communication
  ${CMAKE_SOURCE_DIR}/src/storage
  ${CMAKE_SOURCE_DIR}/src/thread
  )

if(UNIX)
  target_link_libraries(test_system_parameter PRIVATE
    cubrid
    )
else()
  message( SEND_ERROR "system_parameter unit testing is for unix" )
endif ()

add_test(NAME test_system_parameter COMMAND test_system_parameter)
set_tests_properties(test_system_parameter PROPERTIES TIMEOUT 30)
