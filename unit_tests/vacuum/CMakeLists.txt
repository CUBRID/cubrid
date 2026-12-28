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

# a stand-alone VACUUM statement that is interrupted between log blocks fails, and the next one completes (CBRD-28428)
set_source_files_properties(test_vacuum_sa_interrupt.cpp PROPERTIES LANGUAGE CXX)
add_executable(test_vacuum_sa_interrupt test_vacuum_sa_interrupt.cpp)
target_compile_definitions(test_vacuum_sa_interrupt PRIVATE ${COMMON_DEFS} SA_MODE)
target_include_directories(test_vacuum_sa_interrupt PRIVATE ${TEST_INCLUDES})
target_link_libraries(test_vacuum_sa_interrupt LINK_PRIVATE ${EP_LIBS} cubridsa)
add_test(NAME test_vacuum_sa_interrupt
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_with_new_db.sh $<TARGET_FILE:test_vacuum_sa_interrupt>
)
# createdb must come from this build, whatever installation the caller's environment points to
set_tests_properties(test_vacuum_sa_interrupt PROPERTIES
  ENVIRONMENT "CUBRID=${CMAKE_INSTALL_PREFIX}"
  TIMEOUT 60
)
