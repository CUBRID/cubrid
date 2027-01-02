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
message(STATUS "======== CMakeLists.txt")

cmake_minimum_required(VERSION 3.21)

function(with_unit_tests res) # checks for -DUNIT_TESTS=ON or -DUNIT_TEST_???=ON
  get_cmake_property(vars VARIABLES)
  foreach(var ${vars})
    if(var MATCHES "^(UNIT_TESTS|UNIT_TEST_.*)$")
      if(${${var}} STREQUAL "ON")
        set(${res} 1 PARENT_SCOPE)  #at least one unit test was requested
      endif()
    endif()
  endforeach()
endfunction(with_unit_tests)

with_unit_tests(AT_LEAST_ONE_UNIT_TEST)
message("    ==== with_unit_tests() = ${AT_LEAST_ONE_UNIT_TEST}")

#also searches for modules onto cubrid/cmake
# add other Find[LIBRARY].cmake scripts in cubrid/cmake
set(CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake ${CMAKE_MODULE_PATH})

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "No build type selected, default to Debug")
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type (default Debug)")
endif()

project(CUBRID)

#TODO: see why the lines below have no effect
#list(APPEND CMAKE_CXX_SOURCE_FILE_EXTENSIONS "c")
#list(REMOVE_ITEM CMAKE_C_SOURCE_FILE_EXTENSIONS "c")

if(UNIX)
  message(STATUS "  OS = UNIX")
elseif(WIN32)
  message(STATUS "  OS = WIN32")
else()
  message(FATAL_ERROR "OS not supported")
endif()

# options
if(UNIX)
  set(ENABLE_SYSTEMTAP_DEFAULT ON)
  set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/lib")
else(UNIX)
  set(ENABLE_SYSTEMTAP_DEFAULT OFF)
endif(UNIX)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
message(STATUS "  CMAKE_RUNTIME_OUTPUT_DIRECTORY=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")

# FIXME: linux 32bit build mode not working now
option(ENABLE_32BIT "Build for 32-bit banaries (on 64-bit platform)" OFF)
option(ENABLE_SYSTEMTAP "Enable dynamic tracing support using systemtap" ${ENABLE_SYSTEMTAP_DEFAULT})
option(USE_DUMA "Use Detect Unintended Memory Access library" OFF)
option(WITH_JDBC "Build with JDBC driver" ON)
option(WITH_CMSERVER "Build with Manager server" ON)
option(UNIT_TESTS "Unit tests" OFF)
option(WITH_CCI "Build with CCI driver" ON)

# Version info
# TODO: remove BUILD_NUMBER file and replace with VERSION file
if(EXISTS ${CMAKE_SOURCE_DIR}/VERSION)
  set(VERSION_FILE VERSION)
elseif(EXISTS ${CMAKE_SOURCE_DIR}/VERSION-DIST)
  set(VERSION_FILE VERSION-DIST)
else(EXISTS ${CMAKE_SOURCE_DIR}/VERSION)
  message(FATAL_ERROR "Could not find a VERSION file")
endif(EXISTS ${CMAKE_SOURCE_DIR}/VERSION)
message(STATUS "Get version information from ${VERSION_FILE}")
# Generate the same file in other directory to trigger cmake re-configure when the file changes
configure_file(${VERSION_FILE} ${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/${VERSION_FILE}.check_cache COPYONLY)
file(STRINGS ${VERSION_FILE} VERSION_STR)
if(VERSION_STR MATCHES "[0-9]+\\.[0-9]+\\.[0-9]+(\\.[0-9]+)?(-[a-zA-Z0-9_]+)?")
  string(REGEX MATCHALL "[0-9]+|-([A-Za-z0-9_]+)" VERSION_MATCHES ${VERSION_STR})
  list(LENGTH VERSION_MATCHES VERSION_MATCHES_LENGTH)
  list(GET VERSION_MATCHES 0 CUBRID_MAJOR_VERSION)
  list(GET VERSION_MATCHES 1 CUBRID_MINOR_VERSION)
  list(GET VERSION_MATCHES 2 CUBRID_PATCH_VERSION)
else()
  message(FATAL_ERROR "Failed to parse a version string from ${VERSION_FILE} file")
endif()

# Define a function to read the actual Git directory and HEAD for Git Worktrees
function(set_git_dir_from_worktree git_dir head_file)
    file(READ ${CMAKE_SOURCE_DIR}/.git git_dir_content)
    string(REGEX MATCH "gitdir: (.*)/worktrees/(.*)\n" _ ${git_dir_content})
    set(${git_dir} "${CMAKE_MATCH_1}" PARENT_SCOPE)
    set(${head_file} "${CMAKE_MATCH_1}/worktrees/${CMAKE_MATCH_2}/HEAD" PARENT_SCOPE)
endfunction()

if(EXISTS "${CMAKE_SOURCE_DIR}/.git") # Regular Git project
    if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/.git")
        set(GIT_DIR "${CMAKE_SOURCE_DIR}/.git")
        set(HEAD_FILE "${GIT_DIR}/HEAD")
    else() # Git Worktree
        set_git_dir_from_worktree(GIT_DIR HEAD_FILE)
    endif()
endif()

# A Linux build resolves the commit count and hash at build time, not here: a commit on the same branch does not
# re-run CMake, so a version taken now would go stale (CBRD-28253). See cmake/build-version.sh.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CUBRID_VERSION_AT_BUILD TRUE)
  set(CUBRID_VERSION_DIR "${PROJECT_BINARY_DIR}")
  if(PROJECT_BINARY_DIR STREQUAL PROJECT_SOURCE_DIR)
    # do not overwrite the VERSION-DIST of a source package
    set(CUBRID_VERSION_DIR "${PROJECT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}")
  endif()
  find_program(BASH_EXECUTABLE bash REQUIRED)
endif()

if(VERSION_MATCHES_LENGTH GREATER 3)
  list(GET VERSION_MATCHES 3 CUBRID_EXTRA_VERSION)
  if(VERSION_MATCHES_LENGTH GREATER 4)
    list(GET VERSION_MATCHES 4 CUBRID_HASH_TAG)
  endif(VERSION_MATCHES_LENGTH GREATER 4)
elseif(CUBRID_VERSION_AT_BUILD)
  # placeholder until the build resolves it; CPack replaces it in the package file names
  set(CUBRID_EXTRA_VERSION 0)
else(VERSION_MATCHES_LENGTH GREATER 3)
  find_package(Git)
  if(EXISTS "${CMAKE_SOURCE_DIR}/.git" AND GIT_FOUND)
    set(CUBRID_MAJOR_START_DATE "2019-12-12")
    execute_process(COMMAND ${GIT_EXECUTABLE} --version
    COMMAND awk "{ printf \"%s\", $3 }"
    OUTPUT_VARIABLE GIT_VERSION
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    if(GIT_VERSION VERSION_GREATER 1.7.6)
      execute_process(COMMAND ${GIT_EXECUTABLE} rev-list --count --after ${CUBRID_MAJOR_START_DATE} HEAD
        COMMAND awk "{ printf \"%04d\", $1 }"
        OUTPUT_VARIABLE commit_count RESULT_VARIABLE git_result
        ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    else(GIT_VERSION VERSION_GREATER 1.7.6)
      # If you have trouble with execute_process on Windows, it is likely an issue caused by git installation.
      # <git-installation-directory>/bin has two files, bash.exe and sh.exe, that messes up CMake's execute_process
      #
      # There are two possible fixes for this issue:
      # 1. Add <git-installation-directory>/usr/bin to %PATH% environment variable
      # 2. Remove <git-installation-directory>/bin from %PATH% environment variable
      # You may prefer the first option if you want to use git command in command prompt.
      #
      # If both fixes fail, just replace execute_process(...) with set (commit_count 0). It is not a critical step to generate the project.
      # Also you may send us a message at https://www.cubrid.org/contact
      execute_process(COMMAND ${GIT_EXECUTABLE} log --after ${CUBRID_MAJOR_START_DATE} --oneline
        COMMAND wc -l
        COMMAND awk "{ printf \"%04d\", $1 }"
        OUTPUT_VARIABLE commit_count RESULT_VARIABLE git_result
        ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE
        WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    endif(GIT_VERSION VERSION_GREATER 1.7.6)
    if(git_result)
      message(FATAL_ERROR "Could not get count information from Git")
    endif(git_result)
    set(CUBRID_EXTRA_VERSION ${commit_count})
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short=7 HEAD
      OUTPUT_VARIABLE commit_hash RESULT_VARIABLE git_result
      ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    if(git_result)
      message(FATAL_ERROR "Could not get hash information from Git")
    endif(git_result)
    set(CUBRID_HASH_TAG -${commit_hash})
    # Generate the same file in other directory to trigger cmake re-configure when the HEAD changes
    configure_file("${HEAD_FILE}" "${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/HEAD.check_cache" COPYONLY)
  else(EXISTS "${CMAKE_SOURCE_DIR}/.git" AND GIT_FOUND)
    set(CUBRID_EXTRA_VERSION 0)
  endif(EXISTS "${CMAKE_SOURCE_DIR}/.git" AND GIT_FOUND)
endif(VERSION_MATCHES_LENGTH GREATER 3)
set(CUBRID_VERSION ${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}.${CUBRID_PATCH_VERSION}.${CUBRID_EXTRA_VERSION}${CUBRID_HASH_TAG})

set(MAJOR_RELEASE_STRING ${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}.${CUBRID_PATCH_VERSION})
set(PACKAGE_STRING "${PROJECT_NAME} ${MAJOR_RELEASE_STRING}")
set(PRODUCT_STRING "${MAJOR_RELEASE_STRING}")
# TODO: change to string type for RELEASE_STRING, BUILD_NUMBER, BUILD_OS
set(RELEASE_STRING ${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}.${CUBRID_PATCH_VERSION})
# BUILD_NUMBER (digital only version string) for legacy codes
set(BUILD_NUMBER ${CUBRID_MAJOR_VERSION}.${CUBRID_MINOR_VERSION}.${CUBRID_PATCH_VERSION}.${CUBRID_EXTRA_VERSION})
set(BUILD_OS ${CMAKE_SYSTEM_NAME})

# BUILD_TYPE
if(CMAKE_BUILD_TYPE MATCHES "OptDebug")
  set(BUILD_TYPE "optdebug")
elseif(CMAKE_BUILD_TYPE MATCHES "Debug")
  set(BUILD_TYPE "debug")
elseif(CMAKE_BUILD_TYPE MATCHES "Coverage|Profile")
  string(TOLOWER "${CMAKE_BUILD_TYPE} debug" BUILD_TYPE)
elseif(CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo")
  set(BUILD_TYPE "release")
else()
  set(BUILD_TYPE "unknown")
endif()

if(MSVC)
  configure_file(cmake/version.rc.cmake version.rc)
  # TODO: remove version.rc files from win/*
endif(MSVC)

# Language setting
#enable_language(C CXX)

# System check
if(UNIX)
  if(CMAKE_COMPILER_IS_GNUCC)
    if(ENABLE_32BIT AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 4.3.4)
      message(SEND_ERROR "Cannot compile 32-bit program with gcc version (${CMAKE_CXX_COMPILER_VERSION})")
      message(FATAL_ERROR "4.3.4 or higher version is required. (ref. https://gcc.gnu.org/bugzilla/show_bug.cgi?id=16185)")
    endif(ENABLE_32BIT AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 4.3.4)

    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 4.4.7)
      message(SEND_ERROR "Cannot compile with gcc version ${CMAKE_CXX_COMPILER_VERSION}. Require at least 4.4.7.")
    endif(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 4.4.7)

    # C flags for both debug and release build
    set(CMAKE_C_COMMON_FLAGS "-ggdb -fno-omit-frame-pointer -fPIE")
    # C++ flags for both debug and release build
    set(CMAKE_CXX_COMMON_FLAGS "${CMAKE_C_COMMON_FLAGS} -std=c++17")

    # C flags for debug build
    set(CMAKE_C_DEBUG_FLAGS "-ggdb3 -Wall -fno-inline -fstack-protector-strong ${CMAKE_C_COMMON_FLAGS}")
    # C++ flags for debug build
    set(CMAKE_CXX_DEBUG_FLAGS "-ggdb3 -Wall -fno-inline ${CMAKE_CXX_COMMON_FLAGS}")

    # C flags for release build
    set(CMAKE_C_RELEASE_FLAGS "-O2 -DNDEBUG -finline-functions ${CMAKE_C_COMMON_FLAGS}")
    # C++ flags for release build
    set(CMAKE_CXX_RELEASE_FLAGS "-O2 -DNDEBUG -finline-functions ${CMAKE_CXX_COMMON_FLAGS}")

    # C flags for optdebug build (release-level optimization, asserts enabled)
    set(CMAKE_C_OPTDEBUG_FLAGS "-O2 -finline-functions -ggdb3 -Wall -fstack-protector-strong -DCUBRID_OPTDEBUG ${CMAKE_C_COMMON_FLAGS}")
    # C++ flags for optdebug build (release-level optimization, asserts enabled)
    set(CMAKE_CXX_OPTDEBUG_FLAGS "-O2 -finline-functions -ggdb3 -Wall -DCUBRID_OPTDEBUG ${CMAKE_CXX_COMMON_FLAGS}")

    set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} ${CMAKE_C_DEBUG_FLAGS}")
    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} ${CMAKE_CXX_DEBUG_FLAGS}")
    set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} ${CMAKE_C_RELEASE_FLAGS}")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} ${CMAKE_CXX_RELEASE_FLAGS}")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} ${CMAKE_C_RELEASE_FLAGS}")
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${CMAKE_CXX_RELEASE_FLAGS}")
    set(CMAKE_C_FLAGS_OPTDEBUG "${CMAKE_C_FLAGS_OPTDEBUG} ${CMAKE_C_OPTDEBUG_FLAGS}")
    set(CMAKE_CXX_FLAGS_OPTDEBUG "${CMAKE_CXX_FLAGS_OPTDEBUG} ${CMAKE_CXX_OPTDEBUG_FLAGS}")

    if(WITH_SOURCES)
      set(DEBUG_PREFIX_MAP_FLAG "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}/src=${CMAKE_INSTALL_PREFIX}/src")

      set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_C_FLAGS_OPTDEBUG "${CMAKE_C_FLAGS_OPTDEBUG} ${DEBUG_PREFIX_MAP_FLAG}")
      set(CMAKE_CXX_FLAGS_OPTDEBUG "${CMAKE_CXX_FLAGS_OPTDEBUG} ${DEBUG_PREFIX_MAP_FLAG}")
    endif(WITH_SOURCES)

  elseif (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  else()
    message(FATAL_ERROR "We currently do not support ${CMAKE_CXX_COMPILER_ID} compiler")
  endif(CMAKE_COMPILER_IS_GNUCC)
else(UNIX)
  # turn off LinkIncremental option for release build

  #set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
  string(REPLACE "INCREMENTAL:YES" "INCREMENTAL:NO" replaceIncFlag ${CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO})
  set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "/INCREMENTAL:NO ${replaceIncFlag}" )

  string(REPLACE "INCREMENTAL:YES" "INCREMENTAL:NO" replaceIncFlag ${CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO})
  set(CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO "/INCREMENTAL:NO ${replaceIncFlag}" )

  #set( CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /WX /wd4820 /showIncludes" )
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /W3 /wd4820 /std:c++17" )
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /W3" )
  set(CMAKE_CXX_STANDARD 17)
endif(UNIX)

# check target platform
# Test 32/64 bits
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(TARGET_PLATFORM_BITS 64)
else()
  message(FATAL_ERROR "Target platform 32bit is no longer supported as of CUBRID 10.2")
endif()

# FIXME: remove unused checking rule
#include(CheckSymbolExists)
#if(WIN32)
#  check_symbol_exists("_M_AMD64" "" TARGET_ARCH_X64)
#  if(NOT TARGET_ARCH_X64)
#    check_symbol_exists("_M_IX86" "" TARGET_ARCH_X86)
#  endif(NOT TARGET_ARCH_X64)
#else(WIN32)
#  check_symbol_exists("__i386__" "" TARGET_ARCH_X86)
#  check_symbol_exists("__x86_64__" "" TARGET_ARCH_X64)
#endif(WIN32)

set(CUBRID_CONFIGURED_VERSION "${CUBRID_VERSION}")
if(CUBRID_VERSION_AT_BUILD AND NOT VERSION_MATCHES_LENGTH GREATER 3)
  set(CUBRID_CONFIGURED_VERSION "${MAJOR_RELEASE_STRING} (the full version is resolved at build time)")
endif()
message(STATUS "Build ${PROJECT_NAME} ${CUBRID_CONFIGURED_VERSION} ${TARGET_PLATFORM_BITS}bit ${CMAKE_BUILD_TYPE} on ${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}")

# generate parser and lexer
set(CSQL_GRAMMAR_INPUT ${CMAKE_SOURCE_DIR}/src/parser/csql_grammar.y)
set(CSQL_GRAMMAR_OUTPUT ${CMAKE_BINARY_DIR}/csql_grammar.c)
set(CSQL_LEXER_INPUT ${CMAKE_SOURCE_DIR}/src/parser/csql_lexer.l)
set(CSQL_LEXER_OUTPUT ${CMAKE_BINARY_DIR}/csql_lexer.c)
set(LOADER_GRAMMAR_INPUT ${CMAKE_SOURCE_DIR}/src/loaddb/load_grammar.yy)
set(LOADER_GRAMMAR_OUTPUT ${CMAKE_BINARY_DIR}/load_grammar.cpp)
set(LOADER_LEXER_INPUT ${CMAKE_SOURCE_DIR}/src/loaddb/load_lexer.l)
set(LOADER_LEXER_OUTPUT ${CMAKE_BINARY_DIR}/load_lexer.cpp)

# include 3rdparty
message("Including Third Party Libraries")
add_subdirectory(3rdparty)

# CSQL FLEX/BISON targets
# replace old bison directives with new ones
# use add_custom_command because we want to regenerate csql_grammar.yy
# whenever csql_grammar.y is modified
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/csql_grammar.yy
  COMMAND ${CMAKE_COMMAND} -DGRAMMAR_INPUT_FILE=${CMAKE_SOURCE_DIR}/src/parser/csql_grammar.y -DGRAMMAR_OUTPUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/csql_grammar.yy -P ${CMAKE_SOURCE_DIR}/cmake/upgrade_bison_grammar.cmake
  MAIN_DEPENDENCY ${CMAKE_SOURCE_DIR}/src/parser/csql_grammar.y
)

set(CSQL_GRAMMAR_INPUT ${CMAKE_CURRENT_BINARY_DIR}/csql_grammar.yy)

# because csql_grammar.yy are generated through a custom command
# whenever csql_grammar.y is modified, bison and flex will be
# run to create new outputs

set(BISON_CSQL_FLAGS "--no-lines --name-prefix=csql_yy -d -r all")
if(CMAKE_BUILD_TYPE MATCHES "Debug")
  set(BISON_CSQL_FLAGS "${BISON_CSQL_FLAGS} --debug")
endif()

bison_target(csql_grammar ${CSQL_GRAMMAR_INPUT} ${CSQL_GRAMMAR_OUTPUT}
  COMPILE_FLAGS "${BISON_CSQL_FLAGS}")
flex_target(csql_lexer ${CSQL_LEXER_INPUT} ${CSQL_LEXER_OUTPUT}
  COMPILE_FLAGS "--noline --never-interactive --prefix=csql_yy")
add_flex_bison_dependency(csql_lexer csql_grammar)
add_custom_target(gen_csql_grammar DEPENDS ${BISON_csql_grammar_OUTPUTS})
add_custom_target(gen_csql_lexer DEPENDS ${FLEX_csql_lexer_OUTPUTS})

# Loader FLEX/BISON targets
set(BISON_LOADER_FLAGS "-d -r all")
if(CMAKE_BUILD_TYPE MATCHES "Debug")
  set(BISON_LOADER_FLAGS "${BISON_LOADER_FLAGS} --debug")
endif()

bison_target(loader_grammar ${LOADER_GRAMMAR_INPUT} ${LOADER_GRAMMAR_OUTPUT}
  COMPILE_FLAGS "${BISON_LOADER_FLAGS}")
flex_target(loader_lexer ${LOADER_LEXER_INPUT} ${LOADER_LEXER_OUTPUT}
  COMPILE_FLAGS "--noline")
add_flex_bison_dependency(loader_lexer loader_grammar)
add_custom_target(gen_loader_grammar DEPENDS ${BISON_loader_grammar_OUTPUTS})
add_custom_target(gen_loader_lexer DEPENDS ${FLEX_loader_lexer_OUTPUTS})

# Build types
if(CMAKE_BUILD_TYPE MATCHES "Coverage")
  set(CMAKE_CXX_FLAGS_COVERAGE "-g -O0 --coverage -fprofile-arcs -ftest-coverage -std=c++17 -D_GCOV -fPIE"
    CACHE STRING "Flags used by the c++ compiler during coverage build." FORCE)
  set(CMAKE_C_FLAGS_COVERAGE "-g -O0 --coverage -fprofile-arcs -ftest-coverage -D_GCOV -fPIE"
    CACHE STRING "Flags used by the c compiler during coverage build." FORCE)
  set(CMAKE_EXE_LINKER_FLAGS_COVERAGE "-static-libstdc++"
    CACHE STRING "Flags used for linking binaries during coverage build." FORCE)
  set(CMAKE_SHARED_LINKER_FLAGS_COVERAGE "-static-libstdc++"
    CACHE STRING "Flags used for shared libraries during coverage build." FORCE)

  mark_as_advanced(
    CMAKE_CXX_FLAGS_COVERAGE
    CMAKE_C_FLAGS_COVERAGE
    CMAKE_EXE_LINKER_FLAGS_COVERAGE
    CMAKE_SHARED_LINKER_FLAGS_COVERAGE)
endif(CMAKE_BUILD_TYPE MATCHES "Coverage")

if(CMAKE_BUILD_TYPE MATCHES "Profile")
  set(CMAKE_CXX_FLAGS_PROFILE "-g -pg -std=c++17 -fPIE"
    CACHE STRING "Flags used by the c++ compiler during profile build." FORCE)
  set(CMAKE_C_FLAGS_PROFILE "-g -pg -fPIE"
    CACHE STRING "Flags used by the c compiler during profile build." FORCE)

  mark_as_advanced(CMAKE_CXX_FLAGS_PROFILE CMAKE_C_FLAGS_PROFILE)
endif(CMAKE_BUILD_TYPE MATCHES "Profile")

# Profile-guided optimization (CBRD-27335).
# Two-phase build: configure with -DPGO=generate, run a representative training
# workload against that build (processes must exit cleanly so the .gcda counter
# files get written), then reconfigure the SAME binary directory with -DPGO=use.
# GCC locates .gcda files by a name mangled from each object file's absolute
# path, so the generate and use phases must share one binary directory.
set(PGO "OFF" CACHE STRING "Profile-guided optimization phase (OFF, generate, use)")
set_property(CACHE PGO PROPERTY STRINGS OFF generate use)
set(PGO_PROFILE_DIR "${CMAKE_BINARY_DIR}/pgo-profile-data"
  CACHE PATH "Directory where PGO profile data (.gcda) is written and read")
if(PGO STREQUAL "generate" OR PGO STREQUAL "use")
  if(NOT CMAKE_COMPILER_IS_GNUCC)
    message(FATAL_ERROR "PGO=${PGO} is currently supported only with GCC")
  endif()
  if(PGO STREQUAL "generate")
    # -fprofile-update=atomic: cub_server is heavily multi-threaded and racy
    # counter updates corrupt the profile without it.
    set(PGO_FLAGS "-fprofile-generate=${PGO_PROFILE_DIR} -fprofile-update=atomic")
  else()
    # -fprofile-correction repairs residual counter inconsistencies.
    # -Wno-missing-profile: objects never executed during training are expected.
    # -Wno-error=coverage-mismatch tolerates a slightly stale profile.
    # -Wno-error=stringop-overflow=: profile-driven inlining currently trips this
    # warning in src/broker/cas_cgw_odbc.c; demoted until that code is fixed.
    set(PGO_FLAGS "-fprofile-use=${PGO_PROFILE_DIR} -fprofile-correction -Wno-missing-profile -Wno-error=coverage-mismatch -Wno-error=stringop-overflow=")
  endif()
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${PGO_FLAGS}")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${PGO_FLAGS}")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${PGO_FLAGS}")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${PGO_FLAGS}")
  set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} ${PGO_FLAGS}")
  message(STATUS "PGO phase: ${PGO} (profile dir: ${PGO_PROFILE_DIR})")
endif()

# source directories
set(API_DIR                  ${CMAKE_SOURCE_DIR}/src/api)
set(BASE_DIR                 ${CMAKE_SOURCE_DIR}/src/base)
set(BROKER_DIR               ${CMAKE_SOURCE_DIR}/src/broker)
set(CCI_DIR                  ${CMAKE_SOURCE_DIR}/cubrid-cci/src/cci)
set(CM_COMMON_DIR            ${CMAKE_SOURCE_DIR}/src/cm_common)
set(COMMUNICATION_DIR        ${CMAKE_SOURCE_DIR}/src/communication)
set(COMPAT_DIR               ${CMAKE_SOURCE_DIR}/src/compat)
set(CONNECTION_DIR           ${CMAKE_SOURCE_DIR}/src/connection)
set(DEBUGGING_DIR            ${CMAKE_SOURCE_DIR}/src/debugging)
set(EXECUTABLES_DIR          ${CMAKE_SOURCE_DIR}/src/executables)
set(SP_DIR                   ${CMAKE_SOURCE_DIR}/src/sp)
set(LOADDB_DIR               ${CMAKE_SOURCE_DIR}/src/loaddb)
set(METHOD_DIR               ${CMAKE_SOURCE_DIR}/src/method)
set(MONITOR_DIR              ${CMAKE_SOURCE_DIR}/src/monitor)
set(OBJECT_DIR               ${CMAKE_SOURCE_DIR}/src/object)
set(ODBC_DIR                 ${CMAKE_SOURCE_DIR}/src/odbc)
set(OLEDB_DIR                ${CMAKE_SOURCE_DIR}/src/oledb)
set(OPTIMIZER_DIR            ${CMAKE_SOURCE_DIR}/src/optimizer)
set(REWRITER_DIR             ${CMAKE_SOURCE_DIR}/src/optimizer/rewriter)
set(PARSER_DIR               ${CMAKE_SOURCE_DIR}/src/parser)
set(QUERY_DIR                ${CMAKE_SOURCE_DIR}/src/query)
set(REPLICATION_DIR          ${CMAKE_SOURCE_DIR}/src/replication)
set(SESSION_DIR              ${CMAKE_SOURCE_DIR}/src/session)
set(STORAGE_DIR              ${CMAKE_SOURCE_DIR}/src/storage)
set(THREAD_DIR               ${CMAKE_SOURCE_DIR}/src/thread)
set(TOOLS_DIR                ${CMAKE_SOURCE_DIR}/cubrid-cci/src/tools)
set(TRANSACTION_DIR          ${CMAKE_SOURCE_DIR}/src/transaction)
set(APPLIER_DIR              ${CMAKE_SOURCE_DIR}/src/transaction/applier)
set(WRITESET_DIR             ${CMAKE_SOURCE_DIR}/src/transaction/writeset)
set(WIN_TOOLS_DIR            ${CMAKE_SOURCE_DIR}/src/win_tools)
set(XASL_DIR                 ${CMAKE_SOURCE_DIR}/src/xasl)
set(PARALLEL_QUERY_DIR       ${CMAKE_SOURCE_DIR}/src/query/parallel)
set(PARALLEL_MERGE_JOIN_DIR  ${CMAKE_SOURCE_DIR}/src/query/parallel/px_merge_join)
set(PARALLEL_SCAN_DIR        ${CMAKE_SOURCE_DIR}/src/query/parallel/px_scan)
set(PARALLEL_QUERY_EXECUTE_DIR ${CMAKE_SOURCE_DIR}/src/query/parallel/px_query_execute)
set(OPTIMIZER_HISTOGRAM_DIR    ${CMAKE_SOURCE_DIR}/src/optimizer/histogram)

include_directories(${CMAKE_CURRENT_BINARY_DIR})
include_directories(
  include
  src/api
  src/base
  src/broker
  src/communication
  src/compat
  src/connection
  src/debugging
  src/executables
  src/sp
  src/loaddb
  src/method
  src/monitor
  src/object
  src/optimizer
  src/optimizer/histogram
  src/parser
  src/replication
  src/query
  src/session
  src/storage
  src/thread
  src/transaction
  src/transaction/applier
  src/transaction/writeset
  src/xasl
  src/query/parallel/px_merge_join
  src/query/parallel/px_scan
  src/query/parallel/px_scan/index
  src/query/parallel
  src/query/parallel/px_query_execute
  )
if(WITH_CCI)
  include_directories(
    cubrid-cci/src/cci
    cubrid-cci/src/tools
  )
endif(WITH_CCI)

include(CheckFunctionExists)
check_function_exists(asprintf HAVE_ASPRINTF)
check_function_exists(vasprintf HAVE_VASPRINTF)
check_function_exists(basename HAVE_BASENAME)
check_function_exists(dirname HAVE_DIRNAME)
check_function_exists(ctime_r HAVE_CTIME_R)
check_function_exists(localtime_r HAVE_LOCALTIME_R)
check_function_exists(drand48_r HAVE_DRAND48_R)
check_function_exists(gethostbyname_r HAVE_GETHOSTBYNAME_R)
check_function_exists(getopt_long HAVE_GETOPT_LONG)
check_function_exists(open_memstream HAVE_OPEN_MEMSTREAM)
check_function_exists(strdup HAVE_STRDUP)
check_function_exists(strlcpy HAVE_STRLCPY)

if(WIN32)
  set(NOMINMAX 1)
endif(WIN32)

include(CheckIncludeFile)
check_include_file(err.h HAVE_ERR_H)
check_include_file(getopt.h HAVE_GETOPT_H)
check_include_file(inttypes.h HAVE_INTTYPES_H)
check_include_file(libgen.h HAVE_LIBGEN_H)
check_include_file(limits.h HAVE_LIMITS_H)
if(NOT HAVE_LIMITS_H)
  set(PATH_MAX 512)
  set(NAME_MAX 255)
  set(LINE_MAX 2048)
endif(NOT HAVE_LIMITS_H)
if(WIN32)
  set(LINE_MAX 2048)
endif(WIN32)

check_include_file(memory.h HAVE_MEMORY_H)
check_include_file(nl_types.h HAVE_NL_TYPES_H)
check_include_file(regex.h HAVE_REGEX_H)
check_include_file(rpc/des_crypt.h HAVE_RPC_DES_CRYPT_H)
check_include_file(stdbool.h HAVE_STDBOOL_H)
check_include_file(stdint.h HAVE_STDINT_H)
check_include_file(stdlib.h HAVE_STDLIB_H)
check_include_file(stddef.h HAVE_STDDEF_H)
check_include_file(string.h HAVE_STRING_H)
check_include_file(strings.h HAVE_STRINGS_H)
check_include_file(sys/param.h HAVE_SYS_PARAM_H)
check_include_file(sys/stat.h HAVE_SYS_STAT_H)
check_include_file(sys/types.h HAVE_SYS_TYPES_H)
check_include_file(unistd.h HAVE_UNISTD_H)
if(HAVE_STDLIB_H AND HAVE_STDDEF_H)
  set(STDC_HEADERS 1)
endif(HAVE_STDLIB_H AND HAVE_STDDEF_H)

include(CheckTypeSize)
check_type_size(char SIZEOF_CHAR)
check_type_size(short SIZEOF_SHORT)
check_type_size(int SIZEOF_INT)
check_type_size(long SIZEOF_LONG)
check_type_size("long long" SIZEOF_LONG_LONG)
check_type_size("void *" SIZEOF_VOID_P)
check_type_size(byte_t BYTE_T)
check_type_size(int8_t INT8_T)
check_type_size(int16_t INT16_T)
check_type_size(int32_t INT32_T)
check_type_size(int64_t INT64_T)
check_type_size(intptr_t INTPTR_T)
check_type_size(uint8_t UINT8_T)
check_type_size(uint16_t UINT16_T)
check_type_size(uint32_t UINT32_T)
check_type_size(uint64_t UINT64_T)
check_type_size(uintptr_t UINTPTR_T)
check_type_size("off_t" SIZEOF_OFF_T)
if(NOT SIZEOF_OFF_T)
  set(off_t "long int")
endif()
check_type_size("size_t" SIZEOF_SIZE_T)
if(NOT SIZEOF_SIZE_T)
  set(size_t "unsinged int")
endif()
check_type_size("pid_t" SIZEOF_PID_T)
if(NOT SIZEOF_PID_T)
  # TODO: util_sa.c:79 remove typedef int pid_t
  if(NOT WIN32)
    set(pid_t "int")
  endif(NOT WIN32)
endif()
set(CMAKE_REQUIRED_FLAGS "-D_LARGEFILE64_SOURCE -finline-functions")
check_type_size("off64_t" SIZEOF_OFF64_T)
unset(CMAKE_REQUIRED_FLAGS)

include(CheckPrototypeDefinition)
if(HAVE_GETHOSTBYNAME_R)
  check_prototype_definition(gethostbyname_r
    "int gethostbyname_r(const char *name, struct hostent *hp, char *buf, size_t buflen, struct hostent **result, int *herr)"
    "0"
    "netdb.h"
    HAVE_GETHOSTBYNAME_R_GLIBC)
  check_prototype_definition(gethostbyname_r
    "struct hostent *gethostbyname_r(const char *name, struct hostent *hp, char *buf, size_t buflen, int *herr)"
    "NULL"
    "netdb.h"
    HAVE_GETHOSTBYNAME_R_SOLARIS)
  check_prototype_definition(gethostbyname_r
    "int gethostbyname_r(const char *name, struct hostent *hp, struct hostent_data *hdata)"
    "0"
    "netdb.h"
    HAVE_GETHOSTBYNAME_R_HOSTENT_DATA)
endif(HAVE_GETHOSTBYNAME_R)

include(CheckSymbolExists)
if(NOT HAVE_STDBOOL_H)
  check_symbol_exists( "_Bool" stdbool.h HAVE__BOOL)
endif(NOT HAVE_STDBOOL_H)

include(CheckCSourceCompiles)
check_c_source_compiles("#include <sys/time.h>\n#include <time.h>\nmain(){}" TIME_WITH_SYS_TIME)
check_c_source_compiles("#include <stdint.h>
int main() {
  uint64_t i, j, r;
  i = 100; j = 200; r = __sync_bool_compare_and_swap(&i, 100, j);
  if (r == 0 || i != 200) { return(1); }
  i = 100; j = 200; r = __sync_bool_compare_and_swap(&i, 101, j);
  if (r != 0 || i != 100) { return(1); }
  i = 100; j = 200; r = __sync_add_and_fetch(&i, j);
  if (r != 300 || i != 300) { return(1); }
  i = 100; r = __sync_lock_test_and_set(&i, 200);
  if (r != 100 || i != 200) { return(1); }
  return(0);
}"
  HAVE_GCC_ATOMIC_BUILTINS)

include(TestBigEndian)
test_big_endian(WORDS_BIGENDIAN)

if(UNIX)
  include(FindThreads)
endif(UNIX)


configure_file(cmake/config.h.cmake config.h)
# TODO: merge version.h into config.h ?
configure_file(cmake/version.h.cmake version.h)
# build_version.h has the per-commit version: never include it from config.h or version.h (see CBRD-27124).
if(CUBRID_VERSION_AT_BUILD)
  # runs at every build and rewrites build_version.h and VERSION-DIST only when the version changed
  add_custom_target(cubrid_build_version
    COMMAND "${BASH_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/build-version.sh"
      prepare "${PROJECT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}" "${CUBRID_VERSION_DIR}"
    BYPRODUCTS "${PROJECT_BINARY_DIR}/build_version.h" "${CUBRID_VERSION_DIR}/VERSION-DIST"
    COMMENT "Resolving the CUBRID build version"
    VERBATIM)
else(CUBRID_VERSION_AT_BUILD)
  configure_file(cmake/build_version.h.cmake build_version.h)
endif(CUBRID_VERSION_AT_BUILD)

# platform specifie configurations
if(CMAKE_SYSTEM_NAME MATCHES "Linux")
  # Definitions for system
  add_definitions(-DGCC -DLINUX -D_GNU_SOURCE -DI386 -DX86)
  if(SUPPORT_XA)
    add_definitions(-DCCI_XA)
  endif(SUPPORT_XA)
  if(CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Werror -Wformat -Wformat-security -Werror=format-security -Wwrite-strings -Wmissing-prototypes -Wredundant-decls -Wextra -Wno-unused -Wno-unused-result -pthread")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Werror -Wformat -Wformat-security -Werror=format-security -Wwrite-strings  -Wredundant-decls -Wextra -Wno-unused -Wno-unused-result -Wno-unused-parameter -pthread")
  else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wformat -Wformat-security -Werror=format-security -Wwrite-strings -Wno-cast-qual -Wmissing-prototypes -Wredundant-decls -Wextra -Wno-unused -Wno-unused-result -pthread")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wformat -Wformat-security -Werror=format-security -Wwrite-strings -Wno-cast-qual -Wredundant-decls -Wextra -Wno-unused -Wno-unused-result -Wno-unused-parameter -pthread")
  endif()
  # CUBRID compiles its .c sources as C++ on purpose, so the C variable length
  # arrays in them are a deliberate use of a compiler extension, not a defect.
  # Clang is the only compiler here that reports them.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-vla-cxx-extension")
  endif()

  # libstdc++ implements std::atomic<T> for a class type T through the generic
  # __atomic_* builtins, which take a size argument (bestspace.hpp does this with
  # its 8 byte L1/L2/L3 types). GCC lowers those inline; Clang emits a call to
  # __atomic_compare_exchange, which lives in libatomic, and it does so in an
  # optimised build as well as a debug one - cubridsa fails to link without it at
  # -O2. Several targets are affected, so the library is added for all of them.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    find_library(LIBATOMIC_LIBRARY NAMES atomic libatomic.so.1)
    if(LIBATOMIC_LIBRARY)
      link_libraries(${LIBATOMIC_LIBRARY})
    else()
      message(WARNING "libatomic was not found; a Clang build will fail to link.")
    endif()
  endif()
 
  if(SIZEOF_OFF64_T)
    add_definitions( -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64)
  endif(SIZEOF_OFF64_T)

  if(ENABLE_32BIT AND ${CMAKE_SYSTEM_PROCESSOR} MATCHES "x86_64")
    set(CMAKE_C_COMPILER_ARG1 "-m32 -march=i686")
    set(CMAKE_CXX_COMPILER_ARG1 "-m32 -march=i686")
    #set(CMAKE_C_FLAGS "-m32 ${CMAKE_C_FLAGS}")
    #set(CMAKE_CXX_FLAGS "-m32 ${CMAKE_CXX_FLAGS}")
  endif()

  # set hash-style and security hardening linker flags (placed after cmake check_* calls
  # so that check_type_size/check_include_file test binaries are not linked with -pie,
  # which would fail because the test objects are not compiled with -fPIC/-fPIE)
  # These are GNU ld specific flags; guard with CMAKE_COMPILER_IS_GNUCC to avoid
  # linker errors when building with Clang + lld on Linux.
  # --no-undefined: a shared library that uses a symbol which none of its libraries defines (for example a C++ name of
  # a function that is exported with its C name) fails to link, not to load.
  if(CMAKE_COMPILER_IS_GNUCC)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--hash-style=both -Wl,-z,relro,-z,now -pie -static-libstdc++")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,--hash-style=both -Wl,-z,relro,-z,now -Wl,--no-undefined -static-libstdc++")
    set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -Wl,--hash-style=both -Wl,-z,relro,-z,now -static-libstdc++")
  endif(CMAKE_COMPILER_IS_GNUCC)

elseif(CMAKE_SYSTEM_NAME MATCHES "AIX")
  # Definitions for system
  add_definitions(-DGCC -DAIX -D_GNU_SOURCE -DPPC -fsigned-char -D_THREAD_SAFE)

  if(${CMAKE_SYSTEM_PROCESSOR} MATCHES "x86_64")
    add_definitions(-DAIX_PPC64 -D__WORDSIZE=64)
    set(CMAKE_C_COMPILER_ARG1 "-pthread -maix64")
    set(CMAKE_CXX_COMPILER_ARG1 "-pthread -maix64")
    set(CMAKE_EXE_LINKER_FLAGS "-Wl,-bbigtoc -Wl,-brtl -Wl,-bnortllib -Wl,-bnosymbolic -Wl,-bnoautoexp -Wl,-bexpall -Wl,-bmaxdata:0x200000000 -Wl,-bnoipath" CACHE INTERNAL "" FORCE)
  else()
    add_definitions(-D_LARGE_FILES -DAIX_PPC32 -D__WORDSIZE=32)
    set(CMAKE_C_COMPILER_ARG1 "-pthread -maix32")
    set(CMAKE_C_COMPILER_ARG1 "-pthread -maix32")
    set(CMAKE_EXE_LINKER_FLAGS "-Wl,-bbigtoc -Wl,-brtl -Wl,-bnortllib -Wl,-bnosymbolic -Wl,-bnoautoexp -Wl,-bexpall -Wl,-bmaxdata:0x80000000 -Wl,-bnoipath" CACHE INTERNAL "" FORCE)
  endif(${CMAKE_SYSTEM_PROCESSOR} MATCHES "x86_64")
elseif(CMAKE_SYSTEM_NAME MATCHES "Windows")
  add_definitions(-DWIN -DWINDOWS -D_CRT_SECURE_NO_WARNINGS /wd4274 /wd4996 /wd4251 /wd4275)
  string(REPLACE "/DWIN32" "/D_WIN64" CMAKE_CXX_FLAGS ${CMAKE_CXX_FLAGS})
  
  # [WARNING] EXPERIMENTAL OPTION: it can lead the build system to a halt or creating a bad object files.
  # If the build fails unexpectedly, set PARALLEL_JOBS to "0" and try to compile again.
  set(PARALLEL_JOBS "0" CACHE STRING "Specifies the number of jots to build parallel. 0 means OFF")
  if(DEFINED ENV{CMAKE_BUILD_PARALLEL_LEVEL})
    set(PARALLEL_JOBS "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}")
  endif()

  message(STATUS "Build in parallel: ${PARALLEL_JOBS}")

  if(PARALLEL_JOBS GREATER $ENV{NUMBER_OF_PROCESSORS})
    add_definitions(/MP)
  elseif(PARALLEL_JOBS GREATER 0)
    add_definitions(/MP${PARALLEL_JOBS})
  endif(PARALLEL_JOBS GREATER $ENV{NUMBER_OF_PROCESSORS})
endif(CMAKE_SYSTEM_NAME MATCHES "Linux")

# common definitions
set(COMMON_DEFS SYSV MAXPATHLEN=1024 -D_REENTRANT)

# For systemtap options
if(ENABLE_SYSTEMTAP)
  find_program(DTRACE dtrace)
  if(NOT DTRACE)
    message(FATAL_ERROR "The dtrace tool was not found. check PATH or install dtrace")
  endif(NOT DTRACE)
  mark_as_advanced(DTRACE)
  execute_process(COMMAND ${DTRACE} -V OUTPUT_VARIABLE dtrace_version)
  if(dtrace_version MATCHES "Sun D" OR dtrace_version MATCHES "Oracle D")
    message(WARNING "Sun or Oracle D is not supported")
    message(FATAL_ERROR "Please use sourceware.org's systemtap [https://sourceware.org/systemtap/]")
  endif(dtrace_version MATCHES "Sun D" OR dtrace_version MATCHES "Oracle D")
  check_include_file(sys/sdt.h HAVE_SYS_SDT_H)
  if(NOT HAVE_SYS_SDT_H)
    message(FATAL_ERROR "The systemtap support needs sys/sdt.h header")
  endif(NOT HAVE_SYS_SDT_H)

  set(PROBES_SOURCE ${CMAKE_SOURCE_DIR}/contrib/systemtap/probes.d)
  set(PROBES_HEADER ${CMAKE_BINARY_DIR}/probes.h)
  set(PROBES_OBJECT ${CMAKE_BINARY_DIR}/probes.o)
  add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/probes.h ${PROBES_OBJECT}
    COMMAND ${DTRACE} -C -h -s ${PROBES_SOURCE} -o ${PROBES_HEADER}
    COMMAND ${DTRACE} -C -G -s ${PROBES_SOURCE} -o ${PROBES_OBJECT}
    DEPENDS ${PROBES_SOURCE}
    )
  add_custom_target(gen_probes DEPENDS ${PROBES_SOURCE} ${PROBES_HEADER} ${PROBES_OBJECT})
  set_target_properties(gen_probes PROPERTIES LINKER_LANGUAGE C)
endif(ENABLE_SYSTEMTAP)


# For duma option
if(USE_DUMA)
  find_library(DUMA_LIBRARIES duma)
  if(NOT DUMA_LIBRARIES)
    message(FATAL_ERROR "Cannot find DUMA library")
  endif(NOT DUMA_LIBRARIES)
  message(STATUS "Use DUMA library")
endif(USE_DUMA)


# For CUBRID environment variable option
message(STATUS "Default install prefix: ${CMAKE_INSTALL_PREFIX}")
set(CUBRID_PREFIXDIR .)
set(CUBRID_3RDPARTYDIR 3rdparty)
set(CUBRID_BINDIR bin)
set(CUBRID_LIBDIR lib)
set(CUBRID_SRCDIR src)
set(CUBRID_INCLUDEDIR include)
set(CUBRID_VARDIR var)
set(CUBRID_DATADIR share)
set(CUBRID_CONFDIR conf)
set(CUBRID_VMDIR vm)
set(CUBRID_LOCALEDIR msg)
set(CUBRID_LOGDIR log)
set(CUBRID_TMPDIR tmp)
set(CUBRID_SHLOCALESDIR locales)
set(CUBRID_TZDIR timezones)
set(CUBRID_DEMODIR demo)
set(CUBRID_COMPATDIR compat)
set(CUBRID_CCIDIR cci)
set(CUBRID_DATABASES databases)
set(CUBRID_SOCK CUBRID_SOCK)

if(WITH_JDBC AND EXISTS ${CMAKE_SOURCE_DIR}/cubrid-jdbc/src)
  message("Build JDBC Driver from cubird-jdbc submodule")

  set(JDBC_DIR ${CMAKE_SOURCE_DIR}/cubrid-jdbc)
  add_subdirectory(cubrid-jdbc)

  # dist JDBC
  set(CUBRID_JDBCDIR jdbc)

  install(DIRECTORY ${JDBC_DIR}/
    DESTINATION ${CUBRID_JDBCDIR} COMPONENT JDBC
    FILES_MATCHING PATTERN "*.jar"
    PATTERN ".github" EXCLUDE
    PATTERN "cmake" EXCLUDE
    PATTERN "src" EXCLUDE
    PATTERN "output" EXCLUDE
    PATTERN "release" EXCLUDE
    PATTERN "gradle" EXCLUDE
    PATTERN "build" EXCLUDE
    PATTERN ".gradle" EXCLUDE
    PATTERN "lib" EXCLUDE
  )
endif()

# include pl subdirectories
add_subdirectory(pl_engine)

set(JAVA_HOME ${CMAKE_BINARY_DIR}/${CUBRID_VMDIR}/jdk8)
set(ENV{JAVA_HOME} "${JAVA_HOME}")
set(ENV{PATH} "$ENV{JAVA_HOME}/bin:$ENV{PATH}")

# For PL server
find_package(Java REQUIRED)
find_package(JNI REQUIRED)

if(JNI_FOUND)
   set(JAVA_INC ${JAVA_INCLUDE_PATH} ${JAVA_INCLUDE_PATH2})
endif(JNI_FOUND)

message(STATUS "Found Java: ${Java_JAVA_EXECUTABLE}")
message(STATUS "Found JNI: ${JNI_INCLUDE_DIRS}")

# For JVM libraries
if(WIN32)
    set(JVM_LIBS ${JAVA_HOME}/lib/jvm.lib)
    list(APPEND JVM_LIBS -DELAYLOAD:jvm.dll)
endif(WIN32)

if(AT_LEAST_ONE_UNIT_TEST)
  enable_testing()
  add_compile_definitions(CUBRID_UNIT_TEST_ENABLED)
endif()

# include subdirectories
add_subdirectory(upgrade)
add_subdirectory(sa)
add_subdirectory(cs)
add_subdirectory(cubrid)
add_subdirectory(util)
if(WITH_CCI)
  add_subdirectory(cubrid-cci)
  # CCI sources got the version macros from config.h (cci_network.c sends BUILD_NUMBER to the broker as the
  # driver version). They are in build_version.h now, so force-include it into the CCI library without changing
  # the cubrid-cci submodule. Otherwise MAKE_STR (BUILD_NUMBER) silently becomes "BUILD_NUMBER".
  set(cci_target_found FALSE)
  foreach(cci_target cascci cascci_static)
    if(TARGET ${cci_target})
      set(cci_target_found TRUE)
      if(CUBRID_VERSION_AT_BUILD)
        add_dependencies(${cci_target} cubrid_build_version)
      endif(CUBRID_VERSION_AT_BUILD)
      if(MSVC)
        target_compile_options(${cci_target} PRIVATE "/FI${CMAKE_BINARY_DIR}/build_version.h")
      else(MSVC)
        target_compile_options(${cci_target} PRIVATE "SHELL:-include \"${CMAKE_BINARY_DIR}/build_version.h\"")
      endif(MSVC)
    endif(TARGET ${cci_target})
  endforeach(cci_target)
  if(NOT cci_target_found)
    message(FATAL_ERROR "No CCI library target (cascci or cascci_static) to force-include build_version.h into")
  endif(NOT cci_target_found)
endif(WITH_CCI)
if(CUBRID_VERSION_AT_BUILD)
  # the libraries that compile release_string.c, which includes build_version.h
  foreach(version_target cubrid cubridcs cubridsa)
    if(TARGET ${version_target})
      add_dependencies(${version_target} cubrid_build_version)
    endif(TARGET ${version_target})
  endforeach(version_target)
endif(CUBRID_VERSION_AT_BUILD)
add_subdirectory(broker)
add_subdirectory(cm_common)
add_subdirectory(conf)
add_subdirectory(msg)
add_subdirectory(demo)
add_subdirectory(contrib)
add_subdirectory(locales)
add_subdirectory(timezones)
if(AT_LEAST_ONE_UNIT_TEST)
  add_subdirectory(unit_tests)
endif()

if(WIN32)
  add_subdirectory(win)
endif(WIN32)

# for cmserver
if(WITH_CCI AND WITH_CMSERVER AND UNIX AND EXISTS ${CMAKE_SOURCE_DIR}/cubridmanager/server/CMakeLists.txt)
  add_subdirectory(cubridmanager/server)
endif()
# create empty directories
install(DIRECTORY DESTINATION ${CUBRID_3RDPARYDIR})
install(DIRECTORY DESTINATION ${CUBRID_LOGDIR})
install(DIRECTORY DESTINATION ${CUBRID_VARDIR})
install(DIRECTORY DESTINATION ${CUBRID_TMPDIR})
install(DIRECTORY DESTINATION ${CUBRID_DATABASES})
install(DIRECTORY DESTINATION "${CUBRID_VARDIR}/${CUBRID_SOCK}")
install(DIRECTORY ${CMAKE_SOURCE_DIR}/3rdparty/license/
  DESTINATION ${CUBRID_3RDPARTYDIR}
  FILES_MATCHING PATTERN "*.txt")
install(FILES
  ${CMAKE_SOURCE_DIR}/COPYING
  ${CMAKE_SOURCE_DIR}/CREDITS
  ${CMAKE_SOURCE_DIR}/README.md
  ${CMAKE_SOURCE_DIR}/contrib/readme/README_TAR_INSTALL
  DESTINATION ${CUBRID_PREFIXDIR})
# on Windows, databases.txt is create from 'make_cubrid_demo.bat' because databases.txt is deleted in MSI file for install.
install(FILES
  ${CMAKE_SOURCE_DIR}/contrib/readme/databases.txt.sample
  DESTINATION ${CUBRID_DATABASES})
install(FILES
  ${CMAKE_SOURCE_DIR}/contrib/readme/README_SOCK.txt
  DESTINATION ${CUBRID_VARDIR}/${CUBRID_SOCK}
  RENAME README.txt)
install(FILES
  ${CMAKE_SOURCE_DIR}/contrib/readme/README_TMP.txt
  DESTINATION ${CUBRID_TMPDIR}
  RENAME README.txt)

if(CMAKE_BUILD_TYPE MATCHES "OptDebug")
  file(WRITE "${CMAKE_BINARY_DIR}/build_mode.txt" "build_mode=optdebug\n")
  install(FILES "${CMAKE_BINARY_DIR}/build_mode.txt" DESTINATION ${CUBRID_PREFIXDIR})
endif()

if(WITH_SOURCES)
  install(DIRECTORY ${CMAKE_SOURCE_DIR}/src/ DESTINATION ${CUBRID_SRCDIR})
  if(WITH_CCI)
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/cubrid-cci/src/ DESTINATION ${CUBRID_SRCDIR})
  endif(WITH_CCI)
endif(WITH_SOURCES)

# for packaging
if(UNIX)
  set(CPACK_GENERATOR "STGZ;TGZ")
  set(CPACK_SOURCE_GENERATOR "TGZ")
else(UNIX)
  set(CPACK_GENERATOR "ZIP")
endif(UNIX)

if(WITH_CCI)
  if(EXISTS ${CMAKE_SOURCE_DIR}/cubrid-cci/CCI-VERSION-DIST)
    set(VERSION_FILE ${CMAKE_SOURCE_DIR}/cubrid-cci/CCI-VERSION-DIST)
    file(STRINGS ${VERSION_FILE} CCI_VERSION)
  else(EXISTS ${CMAKE_SOURCE_DIR}/cubrid-cci/CCI-VERSION-DIST)
    message(WARRING "Could not find a CCI VERSION file")
    set(CCI_VERSION "0.0.0.0000")
  endif(EXISTS ${CMAKE_SOURCE_DIR}/cubrid-cci/CCI-VERSION-DIST)
message(STATUS "Get version information CCI_VERSION: ${CCI_VERSION}")
endif(WITH_CCI)

set(CPACK_PACKAGE_NAME "${PROJECT_NAME}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "CUBRID Open Source RDBMS")
set(CPACK_PACKAGE_VENDOR "CUBRID Corporation")
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/COPYING")
# for WiX (txt file extension is required)
configure_file(COPYING LICENSE.txt)
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_BINARY_DIR}/LICENSE.txt")
set(CPACK_PACKAGE_VERSION_MAJOR "${CUBRID_MAJOR_VERSION}")
set(CPACK_PACKAGE_VERSION_MINOR "${CUBRID_MINOR_VERSION}")
set(CPACK_PACKAGE_VERSION_PATCH "${CUBRID_PATCH_VERSION}")
set(CPACK_PACKAGE_VERSION "${CUBRID_VERSION}")
if(CMAKE_BUILD_TYPE MATCHES "Debug")
  set(CUBRID_PACKAGE_FILE_SUFFIX "-debug")
elseif(CMAKE_BUILD_TYPE MATCHES "Coverage")
  set(CUBRID_PACKAGE_FILE_SUFFIX "-coverage")
elseif(CMAKE_BUILD_TYPE MATCHES "Profile")
  set(CUBRID_PACKAGE_FILE_SUFFIX "-profile")
else()
  set(CUBRID_PACKAGE_FILE_SUFFIX "")
endif()
if(WIN32)
  set(CPACK_PACKAGE_FILE_NAME "${PROJECT_NAME}-${CMAKE_SYSTEM_NAME}-x64-${CUBRID_VERSION}${CUBRID_PACKAGE_FILE_SUFFIX}")
  set(CCI_PACKAGE_FILE_NAME "${PROJECT_NAME}-CCI-${CMAKE_SYSTEM_NAME}-x64-${CCI_VERSION}${CUBRID_PACKAGE_FILE_SUFFIX}")
else(WIN32)
  set(CPACK_PACKAGE_FILE_NAME "${PROJECT_NAME}-${CUBRID_VERSION}-${CMAKE_SYSTEM_NAME}.${CMAKE_HOST_SYSTEM_PROCESSOR}${CUBRID_PACKAGE_FILE_SUFFIX}")
  set(CCI_PACKAGE_FILE_NAME "${PROJECT_NAME}-CCI-${CCI_VERSION}-${CMAKE_SYSTEM_NAME}.${CMAKE_HOST_SYSTEM_PROCESSOR}${CUBRID_PACKAGE_FILE_SUFFIX}")
endif(WIN32)
set(CPACK_SOURCE_PACKAGE_FILE_NAME "${PROJECT_NAME}-${CUBRID_VERSION}-src")

set(CPACK_COMPONENTS_ALL_IN_ONE_PACKAGE ON)

if(CUBRID_VERSION_AT_BUILD)
  configure_file(cmake/CPackBuildVersion.cmake.in CPackBuildVersion.cmake @ONLY)
endif(CUBRID_VERSION_AT_BUILD)
configure_file(cmake/CPackOptions.cmake.in CPackOptions.cmake)
set(CPACK_PROJECT_CONFIG_FILE "${CMAKE_BINARY_DIR}/CPackOptions.cmake")

if(WIN32)
  set(WIX_PROGRAMFILESFOLDER ProgramFiles64Folder)
  set(WIX_SUPPORTED_PLATFORM 64bit)
  set(WIX_SUPPORTED_PLATFORM_CONDITION "VersionNT64")
  if(MSVC90)
    set(WIX_VCREDIST_MSM Microsoft_VC90_CRT_x86_x64.msm)
    set(WIX_VCREDIST_MFC_MSM Microsoft_VC90_MFC_x86_x64.msm)
  elseif(MSVC10)
    set(WIX_VCREDIST_MSM Microsoft_VC100_CRT_x64.msm)
    set(WIX_VCREDIST_MFC_MSM Microsoft_VC100_MFC_x64.msm)
  elseif(MSVC_VERSION GREATER_EQUAL 1910) # ref. https://cmake.org/cmake/help/v3.9/variable/MSVC_VERSION.html
    set(WIX_VCREDIST_MSM Microsoft_VC141_CRT_x64.msm)
    set(WIX_VCREDIST_MFC_MSM Microsoft_VC141_MFC_x64.msm)
  else()
    message(WARNING "Cannot generate MSI installer with unsupported compiler version")
  endif()
    set_property(INSTALL "${CUBRID_BINDIR}/$<TARGET_FILE_NAME:cubridtray>"
      PROPERTY CPACK_START_MENU_SHORTCUTS "CUBRID Service Tray")
    configure_file(cmake/CPackWixPatch.cmake.in wix_patch.xml @ONLY)
endif(WIN32)

include(CPack)
