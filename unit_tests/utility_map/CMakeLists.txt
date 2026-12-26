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

project (test_utility_map)

# test_utility_map.cpp compiles util_admin.c into itself, so the other sources and the libraries are those of cub_admin
# (CUB_ADMIN_SOURCES in util/CMakeLists.txt). The test loads the client libraries and is not linked with them.
set (TEST_UTILITY_MAP_SRC
  test_utility_map.cpp
  ${EXECUTABLES_DIR}/util_support.c
  ${BASE_DIR}/cubrid_getopt_long.c
  ${BASE_DIR}/porting.c
  )

SET_SOURCE_FILES_PROPERTIES(
  ${TEST_UTILITY_MAP_SRC}
  PROPERTIES LANGUAGE CXX
  )

add_executable(test_utility_map
  ${TEST_UTILITY_MAP_SRC}
  )

target_include_directories(test_utility_map PRIVATE
  ${TEST_INCLUDES}
  )

target_link_libraries(test_utility_map PRIVATE
  ${CMAKE_THREAD_LIBS_INIT}
  ${CMAKE_DL_LIBS}
  )

add_dependencies(test_utility_map
  ${EP_TARGETS}
  cubridsa
  cubridcs
  )

# a process loads one engine library, so each library has a test of its own
add_test(NAME test_utility_map_sa COMMAND test_utility_map sa $<TARGET_FILE:cubridsa>)
add_test(NAME test_utility_map_cs COMMAND test_utility_map cs $<TARGET_FILE:cubridcs>)
set_tests_properties(test_utility_map_sa test_utility_map_cs PROPERTIES TIMEOUT 60)
if(TARGET cubridcs_mc)
  add_dependencies(test_utility_map cubridcs_mc)
  add_test(NAME test_utility_map_cs_mc COMMAND test_utility_map cs $<TARGET_FILE:cubridcs_mc>)
  set_tests_properties(test_utility_map_cs_mc PROPERTIES TIMEOUT 60)
endif()
