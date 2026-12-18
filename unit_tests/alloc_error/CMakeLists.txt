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

project (test_alloc_error)

# alloc_error.hpp is header-only. The test defines its own er_set () to record what the helpers report, so it does
# not link an engine library.
set (TEST_ALLOC_ERROR_SRC
  test_main.cpp
  test_alloc_error.cpp
  )

add_executable(test_alloc_error
  ${TEST_ALLOC_ERROR_SRC}
  )

target_compile_definitions(test_alloc_error PRIVATE
  ${COMMON_DEFS}
  )

target_include_directories(test_alloc_error PRIVATE
  ${TEST_INCLUDES}
  )

add_dependencies(test_alloc_error
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  )

add_test(NAME test_alloc_error COMMAND test_alloc_error)
set_tests_properties(test_alloc_error PROPERTIES TIMEOUT 60)
