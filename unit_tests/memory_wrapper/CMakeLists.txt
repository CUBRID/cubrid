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

project (test_memory_wrapper)

# The macro new of memory_wrapper.hpp exists in the server only. The global operator new and delete that go with it are
# in memory_wrapper.cpp, so build both into the test and leave the server library out.
set (TEST_MEMORY_WRAPPER_SOURCES
  ${BASE_DIR}/memory_monitor_sr.cpp
  ${BASE_DIR}/memory_wrapper.cpp
  test_memory_wrapper.cpp
  )

SET_SOURCE_FILES_PROPERTIES(
  ${TEST_MEMORY_WRAPPER_SOURCES}
  PROPERTIES LANGUAGE CXX
  )

add_executable(test_memory_wrapper
  ${TEST_MEMORY_WRAPPER_SOURCES}
  )

target_compile_definitions(test_memory_wrapper PRIVATE
  ${COMMON_DEFS}
  SERVER_MODE
  )

# memory_monitor_sr.hpp uses a container of TBB
target_include_directories(test_memory_wrapper PRIVATE
  ${TEST_INCLUDES}
  ${TBB_INCLUDES}
  )

target_link_libraries(test_memory_wrapper LINK_PRIVATE
  ${TBB_LIBS}
  )

add_dependencies(test_memory_wrapper
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  ${TBB_TARGETS}
  )

add_test(NAME test_memory_wrapper COMMAND test_memory_wrapper)
