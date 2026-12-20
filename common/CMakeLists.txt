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

# libcubridcommon: the code the programs that are no database engine share (cub_master, cub_commdb, the brokers that
# do not parse SQL, cmstat, cmdep and the thin csql): base and connection sources compiled with no mode macro, so
# their "not SERVER_MODE and not SA_MODE" branches are the ones of such a process. A static archive, so that a
# program that also dlopens libcubridsa (csql -S) does not bind that library's copies of the same functions to its
# own; a shared library that links it does not export them, nor the static libstdc++ (--exclude-libs).
set(COMMON_LIB_SOURCES
  ${BASE_DIR}/chartype.c
  ${BASE_DIR}/databases_file.c
  ${BASE_DIR}/dtoa.c
  ${BASE_DIR}/dynamic_array.c
  ${BASE_DIR}/environment_variable.c
  ${BASE_DIR}/error_context.cpp
  ${BASE_DIR}/error_manager.c
  ${BASE_DIR}/fault_injection.c
  ${BASE_DIR}/filesys_temp.cpp
  ${BASE_DIR}/fixed_alloc.c
  ${BASE_DIR}/cubrid_getopt_long.c
  ${BASE_DIR}/ini_parser.c
  ${BASE_DIR}/intl_support.c
  ${BASE_DIR}/language_support.c
  ${BASE_DIR}/locale_support.c
  ${BASE_DIR}/memory_alloc.c
  ${BASE_DIR}/memory_hash.c
  ${BASE_DIR}/mem_block.cpp
  ${BASE_DIR}/message_catalog.c
  ${BASE_DIR}/misc_string.c
  ${BASE_DIR}/mprec.c
  ${BASE_DIR}/porting.c
  ${BASE_DIR}/printer.cpp
  ${BASE_DIR}/release_string.c
  ${BASE_DIR}/stack_dump.c
  ${BASE_DIR}/system_parameter.c
  ${BASE_DIR}/tz_support.c
  ${BASE_DIR}/unicode_support.c
  ${BASE_DIR}/util_func.c
  ${COMPAT_DIR}/db_date.c
  ${CONNECTION_DIR}/connection_cl.cpp
  ${CONNECTION_DIR}/connection_globals.c
  ${CONNECTION_DIR}/connection_list_cl.cpp
  ${CONNECTION_DIR}/client_support.cpp
  ${CONNECTION_DIR}/connection_support.cpp
  ${CONNECTION_DIR}/heartbeat.c
  ${CONNECTION_DIR}/host_lookup.c
  ${EXECUTABLES_DIR}/util_common.c
  ${HEAPLAYERS_DIR}/customheaps.cpp
  ${HEAPLAYERS_DIR}/lea_heap.c
  ${STORAGE_DIR}/storage_common.c
  )
if(UNIX)
  list(APPEND COMMON_LIB_SOURCES ${CONNECTION_DIR}/tcp.c)
  list(APPEND COMMON_LIB_SOURCES ${BASE_DIR}/dynamic_load.c)
else(UNIX)
  list(APPEND COMMON_LIB_SOURCES ${CONNECTION_DIR}/wintcp.c)
  list(APPEND COMMON_LIB_SOURCES ${BASE_DIR}/rand.c)
endif(UNIX)

SET_SOURCE_FILES_PROPERTIES(${COMMON_LIB_SOURCES} PROPERTIES LANGUAGE CXX)

add_library(cubridcommon STATIC ${COMMON_LIB_SOURCES})
set_target_properties(cubridcommon PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(cubridcommon PRIVATE ${COMMON_DEFS})
target_include_directories(cubridcommon PRIVATE ${EP_INCLUDES})
if(UNIX)
  target_link_libraries(cubridcommon PUBLIC ${EP_LIBS} stdc++fs ${CMAKE_THREAD_LIBS_INIT} ${CMAKE_DL_LIBS} rt)
  target_link_options(cubridcommon INTERFACE "LINKER:--exclude-libs,libcubridcommon.a:libstdc++.a")
else(UNIX)
  target_link_libraries(cubridcommon PUBLIC ${EP_LIBS} ws2_32)
endif(UNIX)
add_dependencies(cubridcommon ${EP_TARGETS})
