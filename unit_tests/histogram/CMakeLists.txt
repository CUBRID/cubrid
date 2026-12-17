#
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

project (test_histogram)

# The histogram blob is written by hist::HistogramBuilder and read by hist::HistogramReader, and the
# client-side estimates (histogram_cl.cpp) read it from a PT_NAME node. cubridsa has all three, so the
# tests run them as they are, without a database.
set (TEST_HISTOGRAM_SOURCES
  test_main.cpp
  test_histogram_header.cpp
  test_histogram_join.cpp
  )

add_executable(test_histogram
  ${TEST_HISTOGRAM_SOURCES}
  )

target_compile_definitions(test_histogram PRIVATE
  SA_MODE
  ${COMMON_DEFS}
  )

target_include_directories(test_histogram PRIVATE
  ${TEST_INCLUDES}
  )

target_link_libraries(test_histogram PRIVATE
  cubridsa
  )

add_dependencies(test_histogram
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  )

add_test(NAME test_histogram COMMAND test_histogram)
set_tests_properties(test_histogram PROPERTIES TIMEOUT 60)
