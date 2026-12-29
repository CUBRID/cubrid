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

set (TEST_THREAD_SOURCES
  test_main.cpp
  test_manager.cpp
  )
set (TEST_THREAD_HEADERS
  test_manager.hpp
  )
SET_SOURCE_FILES_PROPERTIES(
  ${TEST_THREAD_SOURCES}
  PROPERTIES LANGUAGE CXX
  )

add_executable(test_thread
  ${TEST_THREAD_SOURCES}
  ${TEST_THREAD_HEADERS}
  )
  
target_compile_definitions(test_thread PRIVATE
  ${COMMON_DEFS}
  )

target_include_directories(test_thread PRIVATE
  ${TEST_INCLUDES}
  )

target_link_libraries(test_thread LINK_PRIVATE
  test_common
  )
if(UNIX)
  target_link_libraries(test_thread LINK_PRIVATE
    cubrid
    )
elseif(WIN32)
  target_link_libraries(test_thread LINK_PRIVATE
    cubrid-win-lib
    )
else()
  message( SEND_ERROR "Thread unit testing is for unix/windows")
endif ()

# thread_wakeup must not take back a handed-over resource (CBRD-28191). A separate executable so that it does not depend
# on test_manager.
set_source_files_properties(test_wakeup.cpp PROPERTIES LANGUAGE CXX)
add_executable(test_thread_wakeup test_wakeup.cpp)
target_compile_definitions(test_thread_wakeup PRIVATE ${COMMON_DEFS})
target_include_directories(test_thread_wakeup PRIVATE ${TEST_INCLUDES})
target_link_libraries(test_thread_wakeup LINK_PRIVATE test_common)
if(UNIX)
  target_link_libraries(test_thread_wakeup LINK_PRIVATE cubrid)
elseif(WIN32)
  target_link_libraries(test_thread_wakeup LINK_PRIVATE cubrid-win-lib)
endif ()
add_test(NAME test_thread_wakeup COMMAND test_thread_wakeup)
set_tests_properties(test_thread_wakeup PROPERTIES TIMEOUT 60)

# Worker pools must take every task, and keep their threads, when memory runs out. A separate executable because it
# replaces operator new.
set_source_files_properties(test_worker_pool.cpp PROPERTIES LANGUAGE CXX)
add_executable(test_thread_worker_pool test_worker_pool.cpp)
target_compile_definitions(test_thread_worker_pool PRIVATE ${COMMON_DEFS})
target_include_directories(test_thread_worker_pool PRIVATE ${TEST_INCLUDES})
if(UNIX)
  target_link_libraries(test_thread_worker_pool LINK_PRIVATE cubrid)
elseif(WIN32)
  target_link_libraries(test_thread_worker_pool LINK_PRIVATE cubrid-win-lib)
endif ()
add_test(NAME test_thread_worker_pool COMMAND test_thread_worker_pool)
set_tests_properties(test_thread_worker_pool PROPERTIES TIMEOUT 300)
# a request or a stop that comes right before a looper sleeps must not be lost (CBRD-29299)
set_source_files_properties(test_sleep.cpp PROPERTIES LANGUAGE CXX)
add_executable(test_thread_sleep test_sleep.cpp)
target_compile_definitions(test_thread_sleep PRIVATE ${COMMON_DEFS})
target_include_directories(test_thread_sleep PRIVATE ${TEST_INCLUDES})
target_link_libraries(test_thread_sleep LINK_PRIVATE test_common)
if(UNIX)
  target_link_libraries(test_thread_sleep LINK_PRIVATE cubrid)
elseif(WIN32)
  target_link_libraries(test_thread_sleep LINK_PRIVATE cubrid-win-lib)
endif ()
add_test(NAME test_thread_sleep COMMAND test_thread_sleep)
set_tests_properties(test_thread_sleep PROPERTIES TIMEOUT 60)

add_test(NAME test_thread COMMAND test_thread)
set_tests_properties(test_thread PROPERTIES TIMEOUT 60)
