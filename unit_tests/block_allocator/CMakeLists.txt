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

project (test_block_allocator)

# the block allocators and the record descriptor need nothing from the server when they are built for SA_MODE, so
# build them into the test. The test defines the functions they call: a private allocation that can fail, er_set (), the
# read of a slotted page and the packers.
set (TEST_BLOCK_ALLOCATOR_SRC
  ${BASE_DIR}/mem_block.cpp
  ${BASE_DIR}/memory_private_allocator.cpp
  ${STORAGE_DIR}/record_descriptor.cpp
  test_main.cpp
  test_block_allocator.cpp
  )

add_executable(test_block_allocator
  ${TEST_BLOCK_ALLOCATOR_SRC}
  )

target_compile_definitions(test_block_allocator PRIVATE
  SA_MODE
  ${COMMON_DEFS}
  )

target_include_directories(test_block_allocator PRIVATE
  ${TEST_INCLUDES}
  )

add_dependencies(test_block_allocator
  ${CATCH2_TARGET}
  ${EP_TARGETS}
  )

add_test(NAME test_block_allocator COMMAND test_block_allocator)
set_tests_properties(test_block_allocator PROPERTIES TIMEOUT 60)
