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

set(CMSTAT_SOURCES
  ${CM_COMMON_DIR}/cm_mem_cpu_stat.c
  ${CM_COMMON_DIR}/cm_broker_admin.c
  ${CM_COMMON_DIR}/cm_errmsg.c
  ${CM_COMMON_DIR}/cm_utils.c
  ${CM_COMMON_DIR}/cm_broker_jni.c
  )
if(WIN32)
  list(APPEND CMSTAT_SOURCES ${BASE_DIR}/chartype.c)
endif(WIN32)
SET_SOURCE_FILES_PROPERTIES(
    ${CMSTAT_SOURCES}
    PROPERTIES LANGUAGE CXX
  )
SET_SOURCE_FILES_PROPERTIES(
    ${CM_COMMON_DIR}/cm_broker_jni.c
    PROPERTIES LANGUAGE C
  )
if(WIN32)
  list(APPEND ${CMAKE_SOURCE_DIR}/win/cmstat/version.rc)
endif(WIN32)
add_library(cmstat SHARED ${CMSTAT_SOURCES})
set_target_properties(cmstat PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")
set_target_properties(cmstat PROPERTIES PUBLIC_HEADER "${CM_COMMON_DIR}/cm_stat.h")
target_include_directories(cmstat PRIVATE ${JAVA_INC})
target_link_libraries(cmstat LINK_PRIVATE brokeradmin)
if(${CMAKE_SYSTEM_NAME} MATCHES "AIX")
  target_link_libraries(cmstat LINK_PRIVATE perfstat)
elseif(WIN32)
  set_target_properties(cmstat PROPERTIES LINK_FLAGS "/DEF:\"${CMAKE_SOURCE_DIR}/win/cmstat/cmstat.def\"")
  target_link_libraries(cmstat LINK_PRIVATE ws2_32 psapi cubridcommon)
endif()


set(CMDEP_SOURCES
  ${CM_COMMON_DIR}/cm_dep_tasks.c
  ${CM_COMMON_DIR}/cm_dstring.c
  ${CM_COMMON_DIR}/cm_nameval.c
  ${CM_COMMON_DIR}/cm_utils.c
  )
if(WIN32)
  list(APPEND CMDEP_SOURCES ${BASE_DIR}/chartype.c)
endif(WIN32)
SET_SOURCE_FILES_PROPERTIES(
    ${CMDEP_SOURCES}
    PROPERTIES LANGUAGE CXX
  )
add_library(cmdep SHARED ${CMDEP_SOURCES})
set_target_properties(cmdep PROPERTIES SOVERSION "${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}")
set_target_properties(cmdep PROPERTIES PUBLIC_HEADER "${CM_COMMON_DIR}/cm_dep.h")
target_include_directories(cmdep PRIVATE ${EP_INCLUDES})
# The database tasks run SQL over CCI on a session cmdep opens itself on the server's adoption socket, which takes
# CCI's connection handle: cmdep links its own copy of the CCI objects and exports none of them.
add_library(cmdep_cci STATIC $<TARGET_OBJECTS:cascci>)
target_link_libraries(cmdep LINK_PRIVATE cubridcommon cmdep_cci ${EP_LIBS} ${CMAKE_THREAD_LIBS_INIT})
if(UNIX)
  target_link_options(cmdep PRIVATE "LINKER:--exclude-libs,libcmdep_cci.a:libssl.a:libcrypto.a")
endif(UNIX)
if(WIN32)
  set_target_properties(cmdep PROPERTIES LINK_FLAGS "/DEF:\"${CMAKE_SOURCE_DIR}/win/cmdep/cmdep.def\"")
  target_link_libraries(cmdep LINK_PRIVATE ws2_32)
endif()


set(CUB_JOBSA_SOURCES
  ${CM_COMMON_DIR}/cm_class_info_sa.c
  )
SET_SOURCE_FILES_PROPERTIES(
  ${CUB_JOBSA_SOURCES}
  PROPERTIES LANGUAGE CXX
  )
if(WIN32)
  list(APPEND CUB_JOBSA_SOURCES ${CMAKE_BINARY_DIR}/version.rc)
endif(WIN32)
add_executable(cub_jobsa ${CUB_JOBSA_SOURCES})
target_link_libraries(cub_jobsa cubridsa)


set(CUB_SAINFO_SOURCES
  ${CM_COMMON_DIR}/cm_trigger_info_sa.c
  )
SET_SOURCE_FILES_PROPERTIES(
  ${CUB_SAINFO_SOURCES}
  PROPERTIES LANGUAGE CXX
  )
if(WIN32)
  list(APPEND CUB_SAINFO_SOURCES ${CMAKE_BINARY_DIR}/version.rc)
endif(WIN32)
add_executable(cub_sainfo ${CUB_SAINFO_SOURCES})
target_link_libraries(cub_sainfo cubridsa)

install(TARGETS cmstat cmdep cub_jobsa cub_sainfo
  RUNTIME DESTINATION ${CUBRID_BINDIR} COMPONENT Application
  LIBRARY DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
  ARCHIVE DESTINATION ${CUBRID_LIBDIR} COMPONENT Library
  )


# install pdb files for debugging on windows
if(WIN32)
  install(DIRECTORY
    ${CMAKE_CURRENT_BINARY_DIR}/\${CMAKE_INSTALL_CONFIG_NAME}/
    DESTINATION ${CUBRID_BINDIR} COMPONENT Debuginfo
    FILES_MATCHING PATTERN "*.pdb"
    )
endif(WIN32)
