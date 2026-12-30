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

# Unused: on Linux flex and bison come from the system, and only WIN_FLEX_BISON_URL
# below is downloaded. Kept commented out in case bundling is ever revived - the
# versions named here are NOT built or shipped, so they are not a CVE surface.
#set(WITH_FLEX_URL "https://github.com/CUBRID/3rdparty/raw/develop/flex/flex-2.6.4.tar.gz")                    # flex
#set(WITH_BISON_URL "https://github.com/CUBRID/3rdparty/raw/develop/bison/bison-3.4.1.tar.gz")                 # bison
set(WITH_LIBEXPAT_URL "https://github.com/CUBRID/3rdparty/raw/develop/expat/expat-2.8.2.tar.gz")             # expat library sources URL
set(WITH_LIBEDIT_URL "https://github.com/CUBRID/libedit/archive/refs/tags/csql_v1.2.tar.gz")                  # editline library sources URL
set(WITH_RAPIDJSON_URL "https://github.com/CUBRID/3rdparty/raw/develop/rapidjson/v1.1.0-250205.tar.gz")              # rapidjson library sources URL
set(WITH_LIBOPENSSL_URL "https://github.com/CUBRID/3rdparty/raw/develop/openssl/openssl-3.5.7.tar.gz")       # openssl library sources URL
set(WITH_LIBUNIXODBC_URL "https://github.com/CUBRID/3rdparty/raw/develop/unixODBC/unixODBC-2.3.14.tar.gz")     # unixODBC library sources URL
set(WITH_LIBTBB_URL "https://github.com/CUBRID/3rdparty/raw/develop/tbb/v2021.11.0.tar.gz")                   # intel oneTBB library sources URL
set(WITH_RE2_URL "https://github.com/CUBRID/3rdparty/raw/develop/re2/2023-03-01.tar.gz")                      # RE2
set(WITH_LZ4_URL "https://github.com/CUBRID/3rdparty/raw/develop/lz4/lz4-1.10.0.tar.gz")                          # LZ4
set(WIN_FLEX_BISON_URL "https://github.com/CUBRID/3rdparty/raw/develop/win_flex_bison/win_flex_bison-2.5.22.zip") # Windows

# URL_HASH is a hash value used to verify the integrity of a file downloaded from a specified URL.
# It is optional but highly recommended to set this value. If not set, the file will be downloaded
# every time Ninja reconfigures the project, which can be inefficient.
#
# Specifying the URL_HASH ensures:
# 1. The file's integrity is verified against its hash.
# 2. Ninja avoids unnecessary downloads if the file already exists and matches the hash.
#
# How to generate the URL_HASH:
# - Use the `sha256sum` command to compute the hash of the downloaded tarball.
#   Example:
#   $ sha256sum openssl-3.5.7.tar.gz
#   Then set the resulting SHA256 hash in the format: "SHA256=<hash_value>"
#
# Below are the URL_HASH values for different libraries used in this project:
set(WITH_LIBEXPAT_URL_HASH "SHA256=ef7d1994f533c9e7343d6c19f31064fc8ebbcbcaa144be3812b4f43052a05f4c")		# expat library 
set(WITH_LIBEDIT_URL_HASH "SHA256=140312cd2dd22b4981d22448f02ef215fd7685ca57bb90b1427e496234d2d7da")            # editline libray
set(WITH_RAPIDJSON_URL_HASH "SHA256=2d2601a82d2d3b7e143a3c8d43ef616671391034bc46891a9816b79cf2d3e7a8")          # rapidjson library 
set(WITH_LIBOPENSSL_URL_HASH "SHA256=a8c0d28a529ca480f9f36cf5792e2cd21984552a3c8e4aa11a24aa31aeac98e8")         # openssl library 
set(WITH_LIBUNIXODBC_URL_HASH "SHA256=4e2814de3e01fc30b0b9f75e83bb5aba91ab0384ee951286504bb70205524771")        # unixODBC library 
set(WITH_LIBTBB_URL_HASH "SHA256=782ce0cab62df9ea125cdea253a50534862b563f1d85d4cda7ad4e77550ac363")             # intel oneTBB library 
set(WITH_RE2_URL_HASH "SHA256=7a9a4824958586980926a300b4717202485c4b4115ac031822e29aa4ef207e48")		# RE2
set(WITH_LZ4_URL_HASH "SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b")		# LZ4

include (3rdparty_util)

# CUBRID_DOWNLOAD_CACHE holds tarballs fetched ahead of the build.
function(use_download_cache url_var hash)
  if("$ENV{CUBRID_DOWNLOAD_CACHE}" STREQUAL "")
    return()
  endif()
  get_filename_component(name "${${url_var}}" NAME)
  set(dest "$ENV{CUBRID_DOWNLOAD_CACHE}/${url_var}/${name}")
  fetch_verified("${${url_var}}" "${dest}" ${hash})
  set(${url_var} "${dest}" PARENT_SCOPE)
endfunction()

use_download_cache(WITH_LIBEXPAT_URL ${WITH_LIBEXPAT_URL_HASH})
use_download_cache(WITH_LIBEDIT_URL ${WITH_LIBEDIT_URL_HASH})
use_download_cache(WITH_RAPIDJSON_URL ${WITH_RAPIDJSON_URL_HASH})
use_download_cache(WITH_LIBOPENSSL_URL ${WITH_LIBOPENSSL_URL_HASH})
use_download_cache(WITH_LIBUNIXODBC_URL ${WITH_LIBUNIXODBC_URL_HASH})
use_download_cache(WITH_LIBTBB_URL ${WITH_LIBTBB_URL_HASH})
use_download_cache(WITH_RE2_URL ${WITH_RE2_URL_HASH})
use_download_cache(WITH_LZ4_URL ${WITH_LZ4_URL_HASH})

# options for external libraries (BUNDLED, EXTERAL or SYSTEM)
set(WITH_EXTERNAL_PREFIX "EXTERNAL" CACHE STRING "External library prefix (default: EXTERNAL)")
set(WITH_BUNDLED_PREFIX "BUNDLED" CACHE STRING "Bundled library prefix (default: BUNDLED)")
set(WITH_SYSTEM_PREFIX "SYSTEM" CACHE STRING "System library prefix (default: SYSTEM)")

if(UNIX)
  set(WITH_LIBFLEXBISON "${WITH_SYSTEM_PREFIX}" CACHE STRING "Build with flex and bison library (default: SYSTEM)")
else(WIN32)
  set(WITH_LIBFLEXBISON "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with flex and bison library (default: EXTERNAL)")
endif()

set(WITH_LIBEXPAT     "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with expat library (default: EXTERNAL)")
set(WITH_LIBEDIT      "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with editline library (default: EXTERNAL)")
set(WITH_LIBOPENSSL   "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with openssl library (default: EXTERNAL)")
set(WITH_LIBUNIXODBC  "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with unixODBC library (default: EXTERNAL)")
set(WITH_RE2          "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with re2 library (default: EXTERNAL)")
set(WITH_LZ4          "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with lz4 library (default: EXTERNAL)")
set(WITH_LIBTBB       "${WITH_EXTERNAL_PREFIX}" CACHE STRING "Build with TBB library (default: EXTERNAL)")

message(STATUS "Build with flex and bison library: ${WITH_LIBFLEXBISON}")
message(STATUS "Build with expat library: ${WITH_LIBEXPAT}")
message(STATUS "Build with editline library: ${WITH_LIBEDIT}")
message(STATUS "Build with openssl library: ${WITH_LIBOPENSSL}")
message(STATUS "Build with unixODBC library: ${WITH_LIBUNIXODBC}")
message(STATUS "Build with RE2 library: ${WITH_RE2}")
message(STATUS "Build with LZ4 library: ${WITH_LZ4}")
message(STATUS "Build with TBB library: ${WITH_LIBTBB}")

macro(ADD_BY_PRODUCTS_VARIABLE prefix_dependee)
  if (CMAKE_GENERATOR MATCHES "Ninja")
    set(${prefix_dependee}_BYPRODUCTS BUILD_BYPRODUCTS "${ARGN}")
  endif()
endmacro()

# For external library options
include(ExternalProject)

# Timestamp extracted sources at extraction time, not with the timestamps stored in
# the archive. Otherwise a changed URL can extract sources that look older than
# objects built from the previous archive, and nothing rebuilds. Guarded because the
# policy is CMake 3.24 and this project requires 3.21.
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

set (3RDPARTY_LIBS_DIR ${CMAKE_BINARY_DIR}/3rdparty)
set_property(DIRECTORY PROPERTY EP_BASE "${3RDPARTY_LIBS_DIR}")

# What CUBRID adds to every third-party library built below: -fPIC because these
# are static archives linked into CUBRID's shared libraries, -w because their
# warnings are not actionable here.
#
# The optimization level stays per-library, at whatever upstream declares and
# tests; debug info is not carried over. Beware how flags reach a library: a make
# command-line variable overrides the Makefile's own assignments, and CFLAGS given
# to configure suppresses autoconf's "-g -O2". Passing only -fPIC or -w leaves the
# library at -O0.
set(3RDPARTY_COMMON_FLAGS "-fPIC -w")

# restates the level from autoconf's "-g -O2", which supplying CFLAGS suppresses.
# No CXXFLAGS: none of these compile C++ in the target this build runs.
set(DEFAULT_CONFIGURE_OPTS <SOURCE_DIR>/configure --prefix=${CMAKE_BINARY_DIR}/3rdparty --enable-static --disable-shared --with-pic "CFLAGS=-O2 ${3RDPARTY_COMMON_FLAGS}")

# Job count for the libraries whose BUILD_COMMAND drives make directly. CMake does
# not forward its own -j to an ExternalProject's custom BUILD_COMMAND, and the
# default generator here is Ninja, so there is no jobserver to inherit either.
#
# ProcessorCount() reports host cores and ignores a cgroup CPU quota, so on a
# constrained CI runner it can be many times the share this build actually gets.
# An explicit CMAKE_BUILD_PARALLEL_LEVEL wins; otherwise the count is capped.
include(ProcessorCount)
if(DEFINED ENV{CMAKE_BUILD_PARALLEL_LEVEL} AND "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}" MATCHES "^[1-9][0-9]*$")
  set(3RDPARTY_NPROC "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}")
else()
  ProcessorCount(3RDPARTY_NPROC)
  if(3RDPARTY_NPROC EQUAL 0)
    set(3RDPARTY_NPROC 1)
  elseif(3RDPARTY_NPROC GREATER 16)
    set(3RDPARTY_NPROC 16)
  endif()
endif()
message(STATUS "Build 3rdparty libraries with make -j${3RDPARTY_NPROC}")

if(UNIX AND NOT CMAKE_GENERATOR MATCHES "Ninja")
  message(FATAL_ERROR "The bundled 3rdparty build requires the Ninja generator (cmake -G Ninja).")
endif()
set(3RDPARTY_MAKE make -j${3RDPARTY_NPROC} AUTOCONF=: AUTOHEADER=: AUTOMAKE=: ACLOCAL=:)

# How CUBRID waits for these libraries. Ninja holds every object of a target until
# all of the target's dependencies finish, so making the engine depend on whole
# libraries keeps all engine compilation idle until the slowest library is built.
# Instead:
#  - EP_TARGETS lists the steps after which a library's headers exist. Engine
#    targets depend on these, so compilation starts as soon as the headers it can
#    include are there. Most headers come straight from the extracted sources, so
#    for most libraries that is the download step.
#  - <LIB>_LIBS name archives that the library's build step itself writes and
#    declares as BUILD_BYPRODUCTS. A target that links one therefore waits for that
#    build step file-by-file, without waiting at compile time.
#  - Libraries whose sources hold private headers next to the public ones (expat,
#    libedit, OpenSSL) get a "headers" step that copies the public headers alone into
#    ${3RDPARTY_INCLUDE_DIR}; exposing their source directories would let a private
#    header such as libedit's search.h shadow a system one. An object reads only
#    headers of steps it waited for, so the shared directory is safe. It is not
#    ${3RDPARTY_LIBS_DIR}/include, where a build directory configured before this
#    scheme still holds installed headers, oneTBB's among them, that would be found
#    ahead of the current sources.
#  - unixODBC's install step puts libodbc.so and the ODBC headers into
#    ${3RDPARTY_LIBS_DIR}, so only the gateway targets, which use them, depend on the
#    whole libodbc target (see broker/CMakeLists.txt).
set(3RDPARTY_INCLUDE_DIR ${3RDPARTY_LIBS_DIR}/headers)
# A missing dependency on these steps passes incremental builds and fails clean builds
# only now and then. After a build, "ninja check_3rdparty_order_deps" proves that every
# object that read a 3rdparty header waited for the step that provides it, and that no
# object waits for a whole library again. See README.md.
if(UNIX)
  find_package(Python3 3.7 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    # The ninja of this build: another version can discard the .ninja_deps it reads.
    add_custom_target(check_3rdparty_order_deps
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/cmake/check_3rdparty_order_deps.py
              --ninja ${CMAKE_MAKE_PROGRAM} ${CMAKE_BINARY_DIR}
      COMMENT "Checking how objects wait for the 3rdparty libraries"
      USES_TERMINAL
      )
  else()
    message(STATUS "No check_3rdparty_order_deps target: it needs Python 3.7 or newer")
  endif()
endif(UNIX)

# For Windows
if(WIN32)
  # directory path for Windows
  set(WINDOWS_BASE_DIR ${CMAKE_SOURCE_DIR}/win)
  set(WINDOWS_EXTERNAL_DIR ${WINDOWS_BASE_DIR}/3rdparty)
  set(WINDOWS_EXTERNAL_LIB_DIR ${WINDOWS_EXTERNAL_DIR}/lib64)
  set(WINDOWS_EXTERNAL_INCLUDE_DIR ${WINDOWS_EXTERNAL_DIR}/include)
  # if(CMAKE_BUILD_TYPE MATCHES "Debug")
  #   set(WINDOWS_EXTERNAL_DLL_DIR ${WINDOWS_EXTERNAL_DIR}/dll_debug)
  # else()
    set(WINDOWS_EXTERNAL_DLL_DIR ${WINDOWS_EXTERNAL_DIR}/dll)
  # endif()
endif(WIN32)

# WITH_LIBFLEXBISON can have multiple values with different meanings
# on Linux:
# * "SYSTEM"   - use flex and bison library located in the system.
# on Windows:
# * "EXTERNAL" - (default) builds flex and bison library from URL
# * "SYSTEM"   - use flex and bison library installed by chocolately
if(WITH_LIBFLEXBISON STREQUAL "EXTERNAL")
  if(WIN32)
    # bison and flex for Windows
    set(WIN_FLEX_BISON_FILENAME "${WINDOWS_EXTERNAL_DIR}/Download/win_flex_bison.zip")
    file(DOWNLOAD ${WIN_FLEX_BISON_URL} ${WIN_FLEX_BISON_FILENAME} INACTIVITY_TIMEOUT 600)

    set(WIN_FLEX_BISON_INSTALL_DIR "${WINDOWS_EXTERNAL_DIR}/Install/win_flex_bison")
    file(MAKE_DIRECTORY ${WIN_FLEX_BISON_INSTALL_DIR})
    execute_process(COMMAND ${CMAKE_COMMAND} -E tar -xf ${WIN_FLEX_BISON_FILENAME} WORKING_DIRECTORY ${WIN_FLEX_BISON_INSTALL_DIR})
    set (CMAKE_PREFIX_PATH ${CMAKE_PREFIX_PATH} ${WIN_FLEX_BISON_INSTALL_DIR} PARENT_SCOPE)

    execute_process(
      COMMAND ${CMAKE_COMMAND} -E echo "  copying ${WIN_FLEX_BISON_INSTALL_DIR}/FlexLexer.h to ${WINDOWS_EXTERNAL_INCLUDE_DIR}/FlexLexer.h"
      COMMAND ${CMAKE_COMMAND} -E copy ${WIN_FLEX_BISON_INSTALL_DIR}/FlexLexer.h ${WINDOWS_EXTERNAL_INCLUDE_DIR}/FlexLexer.h
    )
	
    set(BISON_ROOT_DIR "${WIN_FLEX_BISON_INSTALL_DIR}")
    set(FLEX_ROOT_DIR "${WIN_FLEX_BISON_INSTALL_DIR}")
    set(BISON_EXECUTABLE "${WIN_FLEX_BISON_INSTALL_DIR}/win_bison.exe")
    set(FLEX_EXECUTABLE "${WIN_FLEX_BISON_INSTALL_DIR}/win_flex.exe")

    set(BISON_ROOT_DIR "${BISON_ROOT_DIR}" PARENT_SCOPE)
    set(FLEX_ROOT_DIR "${FLEX_ROOT_DIR}" PARENT_SCOPE)
    set(BISON_EXECUTABLE "${BISON_EXECUTABLE}" PARENT_SCOPE)
    set(FLEX_EXECUTABLE "${FLEX_EXECUTABLE}" PARENT_SCOPE)
  else(UNIX)
    message(FATAL_ERROR "Building flex and bison library from URL is not supported")
  endif(WIN32)
elseif(WITH_LIBFLEX STREQUAL "SYSTEM")
	include(FindFLEX)
	include(FindBISON)
endif()

find_package(FLEX 2.5.34 REQUIRED)
find_package(BISON 3.0.0 REQUIRED)

if(NOT BISON_FOUND OR NOT FLEX_FOUND)
  if(UNIX)
    message(FATAL_ERROR "Please install bison and flex.")
  else()
    message(
      FATAL_ERROR
      "Please install bison and flex.\nDownload the latest archive from"
      " https://github.com/lexxmark/winflexbison/releases"
      " extract it to a directory in the Path (e.g. %USERPROFILE%\\AppData\\Local\\Microsoft\\WindowsApps)"
      " and retry running cmake."
    )
  endif()
endif(NOT BISON_FOUND OR NOT FLEX_FOUND)

# WITH_LIBEXPAT can have multiple values with different meanings
# on Linux:
# * "EXTERNAL" - (default) builds expat library from URL stored in ${WITH_LIBEXPAT_URL} uses the library created by the build
# * "SYSTEM"   - use expat library located in:
#                  ${WITH_EXTERNAL_LIBS_PATH}
#                  ${WITH_LIBEXPAT_ROOT_PATH}/lib
#                use expat headers located in:
#                  ${WITH_EXTERNAL_HEADERS_PATH}
#                  ${WITH_LIBEXPAT_ROOT_PATH}/include
# on Windows:
# * "EXTERNAL" - (default) uses the prebuilt library from cubrid/win/3rdparty
set(LIBEXPAT_TARGET libexpat)
if(WITH_LIBEXPAT STREQUAL "EXTERNAL")
  if(UNIX)
    set(LIBEXPAT_LIBS ${3RDPARTY_LIBS_DIR}/Build/libexpat/lib/.libs/libexpat.a)
    set(LIBEXPAT_INCLUDES ${3RDPARTY_INCLUDE_DIR})
    ADD_BY_PRODUCTS_VARIABLE ("LIBEXPAT" ${LIBEXPAT_LIBS})
    externalproject_add(${LIBEXPAT_TARGET}
      URL                  ${WITH_LIBEXPAT_URL}
      URL_HASH             ${WITH_LIBEXPAT_URL_HASH}
      LOG_CONFIGURE        TRUE
      LOG_BUILD            TRUE
      TIMEOUT              600
      DOWNLOAD_NO_PROGRESS 1
      STEP_TARGETS         headers
      # CentOS 6 (glibc 2.12, kernel headers 2.6.32) exposes no getrandom/getentropy/
      # arc4random nor the SYS_getrandom syscall, so expat's build-time entropy source
      # detection fails with an #error. --with-dev-urandom adds /dev/urandom as a further
      # fallback; newer hosts still pick getentropy or getrandom ahead of it. Prefer the
      # configure option over defining XML_DEV_URANDOM through CPPFLAGS, so that the
      # configure summary and expat_config.h record what was actually built.
      CONFIGURE_COMMAND    ${DEFAULT_CONFIGURE_OPTS} --without-xmlwf --without-docbook --with-dev-urandom
                           --without-examples --without-tests --disable-dependency-tracking
      BUILD_COMMAND        ${3RDPARTY_MAKE} -C lib all
      INSTALL_COMMAND      ""
      "${LIBEXPAT_BYPRODUCTS}"
      )
    externalproject_add_step(${LIBEXPAT_TARGET} headers
      COMMAND   ${CMAKE_COMMAND} -E make_directory ${3RDPARTY_INCLUDE_DIR}
      COMMAND   ${CMAKE_COMMAND} -E copy_if_different <SOURCE_DIR>/lib/expat.h <SOURCE_DIR>/lib/expat_external.h ${3RDPARTY_INCLUDE_DIR}
      DEPENDEES download
      )
    list(APPEND EP_TARGETS ${LIBEXPAT_TARGET}-headers)
  elseif(WIN32)
    set(LIBEXPAT_LIBS ${WINDOWS_EXTERNAL_LIB_DIR}/libexpat.lib)
    set(LIBEXPAT_INCLUDES ${WINDOWS_EXTERNAL_INCLUDE_DIR})
    add_custom_target(${LIBEXPAT_TARGET}
      COMMAND ${CMAKE_COMMAND} -E echo "  copying ${WINDOWS_EXTERNAL_DLL_DIR}/libexpat64.dll to ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/libexpat.dll"
      COMMAND ${CMAKE_COMMAND} -E copy ${WINDOWS_EXTERNAL_DLL_DIR}/libexpat64.dll ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/libexpat.dll
    )
    list(APPEND EP_TARGETS ${LIBEXPAT_TARGET})
  endif(UNIX)
elseif(WITH_LIBEXPAT STREQUAL "SYSTEM")
  if(UNIX)
    find_library(LIBEXPAT_LIBS NAMES libexpat.a PATHS ${WITH_EXTERNAL_LIBS_PATH} ${WITH_LIBEXPAT_ROOT_PATH}/lib REQUIRED)
    find_path(LIBEXPAT_INCLUDES NAMES expat.h expat_config.h expat_external.h PATHS ${WITH_EXTERNAL_HEADERS_PATH} ${WITH_LIBEXPAT_ROOT_PATH}/include REQUIRED)

    message(STATUS "Found expat library: ${LIBEXPAT_LIBS}")
    message(STATUS "Found expat headers: ${LIBEXPAT_INCLUDES}")
  endif(UNIX)
endif()
list(APPEND EP_INCLUDES ${LIBEXPAT_INCLUDES})
list(APPEND EP_LIBS ${LIBEXPAT_LIBS})

# WITH_LIBEDIT can have multiple values with different meanings
# on Linux:
# * "EXTERNAL" - (default) builds editline library from URL stored in ${WITH_LIBEDIT_URL} uses the library created by the build
# * "SYSTEM"   - use editline library located in:
#                  ${WITH_EXTERNAL_LIBS_PATH}
#                  ${WITH_LIBEDIT_ROOT_PATH}/lib
#                use editline headers located in:
#                  ${WITH_EXTERNAL_HEADERS_PATH}
#                  ${WITH_LIBEDIT_ROOT_PATH}/include
if(UNIX)
  set(LIBEDIT_TARGET libedit)
  if(WITH_LIBEDIT STREQUAL "EXTERNAL")
    set(LIBEDIT_LIBS ${3RDPARTY_LIBS_DIR}/Build/libedit/src/.libs/libedit.a)
    set(LIBEDIT_INCLUDES ${3RDPARTY_INCLUDE_DIR})
    ADD_BY_PRODUCTS_VARIABLE ("LIBEDIT" ${LIBEDIT_LIBS})
    externalproject_add(${LIBEDIT_TARGET}
      URL                  ${WITH_LIBEDIT_URL}
      URL_HASH             ${WITH_LIBEDIT_URL_HASH}
      LOG_BUILD            TRUE
      TIMEOUT              600
      DOWNLOAD_NO_PROGRESS 1
      STEP_TARGETS         headers
      CONFIGURE_COMMAND    "LDFLAGS=-L${3RDPARTY_LIBS_DIR}" ${DEFAULT_CONFIGURE_OPTS} LIBS=-ldl
                           --disable-examples --disable-dependency-tracking
      # src/ only; "all" there also generates the BUILT_SOURCES headers libedit needs.
      BUILD_COMMAND        ${3RDPARTY_MAKE} -C src all
      INSTALL_COMMAND      ""
      "${LIBEDIT_BYPRODUCTS}"
      )
    externalproject_add_step(${LIBEDIT_TARGET} headers
      COMMAND   ${CMAKE_COMMAND} -E make_directory ${3RDPARTY_INCLUDE_DIR}/editline
      COMMAND   ${CMAKE_COMMAND} -E copy_if_different <SOURCE_DIR>/src/editline/readline.h ${3RDPARTY_INCLUDE_DIR}/editline
      COMMAND   ${CMAKE_COMMAND} -E copy_if_different <SOURCE_DIR>/src/histedit.h ${3RDPARTY_INCLUDE_DIR}
      DEPENDEES download
      )
    if(TARGET ${LIBNCURSES_TARGET})
      add_dependencies(${LIBEDIT_TARGET} ${LIBNCURSES_TARGET})
    endif()
    list(APPEND EP_TARGETS ${LIBEDIT_TARGET}-headers)
  elseif(WITH_LIBEDIT STREQUAL "SYSTEM")
    find_library(LIBEDIT_LIBS NAMES libedit.a PATHS ${WITH_EXTERNAL_LIBS_PATH} ${WITH_LIBEDIT_ROOT_PATH}/lib REQUIRED)
    find_path(LIBEDIT_INCLUDES NAMES editline/readline.h histedit.h PATHS ${WITH_EXTERNAL_HEADERS_PATH} ${WITH_LIBEDIT_ROOT_PATH}/include REQUIRED)

    message(STATUS "Found editline library: ${LIBEDIT_LIBS}")
    message(STATUS "Found editline headers: ${LIBEDIT_INCLUDES}")
  endif()
  list(APPEND EP_LIBS ${LIBEDIT_LIBS})
  list(APPEND EP_INCLUDES ${LIBEDIT_INCLUDES})
endif(UNIX)

# LZ4
#
set(LZ4_TARGET lz4)
if(WIN32) # msvc-built lz4 v1.9.2 libraries 
  set(LZ4_INCLUDES ${WINDOWS_EXTERNAL_DIR}/lz4/include)
  set(LZ4_LIBS ${WINDOWS_EXTERNAL_DIR}/lz4/bin/liblz4.lib)
  set(LZ4_DLL ${WINDOWS_EXTERNAL_DIR}/lz4/bin/liblz4.dll)

  add_custom_target(${LZ4_TARGET}
    COMMAND ${CMAKE_COMMAND} -E echo "  copying ${LZ4_DLL} to ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/liblz4.dll"
    COMMAND ${CMAKE_COMMAND} -E copy ${LZ4_DLL} ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/liblz4.dll
  )
  list(APPEND EP_TARGETS ${LZ4_TARGET})
else()
  set(LZ4_INCLUDES ${3RDPARTY_LIBS_DIR}/Source/lz4/lib)
  set(LZ4_LIBS ${3RDPARTY_LIBS_DIR}/Source/lz4/lib/liblz4.a)
  ADD_BY_PRODUCTS_VARIABLE ("LZ4" ${LZ4_LIBS})
  externalproject_add(${LZ4_TARGET}
    URL                  ${WITH_LZ4_URL}
    URL_HASH             ${WITH_LZ4_URL_HASH}
    TIMEOUT              600
    LOG_BUILD            TRUE
    DOWNLOAD_NO_PROGRESS 1
    CONFIGURE_COMMAND     ""                  # no configure
    BUILD_IN_SOURCE       true                # lz4 Makefile is designed to run locally
    # Build only the library (lib/); CUBRID does not use the lz4 CLI. Since LZ4 1.10.0
    # the CLI (programs/timefn.c) calls clock_gettime(), which needs -lrt on old glibc
    # (< 2.17, e.g. CentOS 6) and would otherwise fail to link.
    #
    # LZ4 1.10.0 removed MOREFLAGS; lib/Makefile now takes user flags through
    # USERCFLAGS ("USERCFLAGS := -O3 $(CFLAGS)", "CFLAGS = $(DEBUGFLAGS) $(USERCFLAGS)").
    # Passing CFLAGS= on the command line would override that Makefile assignment and
    # drop -O3, so the level is restated here. Without this the archive is built
    # without -fPIC and cannot be linked into libcubridcs.so.
    # The liblz4.a target skips the shared library, which CUBRID does not use.
    #
    # The liblz4.a rule compiles all sources in one compiler call, so it cannot run in
    # parallel. Build the objects through make's implicit rule, which expands the same
    # CFLAGS and CPPFLAGS, then archive them as that rule does.
    STEP_TARGETS          download
    BUILD_COMMAND         ${3RDPARTY_MAKE} -C lib "USERCFLAGS=-O3 ${3RDPARTY_COMMON_FLAGS}" lz4.o lz4file.o lz4frame.o lz4hc.o xxhash.o
          COMMAND         ${CMAKE_AR} rcs lib/liblz4.a lib/lz4.o lib/lz4file.o lib/lz4frame.o lib/lz4hc.o lib/xxhash.o
    INSTALL_COMMAND       ""                  # suppress install
    "${LZ4_BYPRODUCTS}"
  )
  list(APPEND EP_TARGETS ${LZ4_TARGET}-download)
endif()
list(APPEND EP_LIBS ${LZ4_LIBS})
list(APPEND EP_INCLUDES ${LZ4_INCLUDES})

# WITH_LOBOPENSSL can have multiple values with different meanings
# on Linux:
# * "EXTERNAL" - (default) builds openssl library from URL stored in ${WITH_LIBOPENSSL_URL} uses the library created by the build
# * "SYSTEM"   - use openssl library located in:
#                  ${WITH_EXTERNAL_LIBS_PATH}
#                  ${WITH_LIBOPENSSL_ROOT_PATH}/lib
#                use openssl headers located in:
#                  ${WITH_EXTERNAL_HEADERS_PATH}
#                  ${WITH_LIBOPENSSL_ROOT_PATH}/include
# on Windows:
# * "EXTERNAL" - (default) uses the prebuilt library from cubrid/win/3rdparty
if(WITH_LIBOPENSSL STREQUAL "EXTERNAL")
  if(UNIX)
    set(LIBOPENSSL_TARGET libopenssl)
    #compile OpenSSL library given an internet url to a OpenSSL archive
    #e.g. https://www.openssl.org/source/openssl-3.5.7.tar.gz
    set(LIBOPENSSL_LIBS ${3RDPARTY_LIBS_DIR}/Build/libopenssl/libssl.a ${3RDPARTY_LIBS_DIR}/Build/libopenssl/libcrypto.a)
    set(LIBOPENSSL_INCLUDES ${3RDPARTY_INCLUDE_DIR})
    ADD_BY_PRODUCTS_VARIABLE ("LIBOPENSSL" ${LIBOPENSSL_LIBS})
    externalproject_add(${LIBOPENSSL_TARGET}
      URL                  ${WITH_LIBOPENSSL_URL}
      URL_HASH             ${WITH_LIBOPENSSL_URL_HASH}
      LOG_CONFIGURE        TRUE
      LOG_BUILD            TRUE
      # 50 MB, an order of magnitude larger than the other tarballs: 600s would demand
      # a sustained 87 KB/s. INACTIVITY_TIMEOUT still fails a dead connection fast.
      TIMEOUT              1800
      INACTIVITY_TIMEOUT   60
      DOWNLOAD_NO_PROGRESS 1
      # no-shared + no-module: build static libs only and compile the legacy
      # provider into libcrypto so DES-ECB is usable via OSSL_PROVIDER_add_builtin()
      # without shipping an external ossl-modules/legacy module.
      #
      # no-tests/no-docs/no-apps + the build_libs target: OpenSSL 3.x puts every fuzz
      # and test binary in PROGRAMS, and "all" is "build_sw build_docs". CUBRID links
      # libssl.a and libcrypto.a only, from the build tree; nothing is installed.
      CONFIGURE_COMMAND    <SOURCE_DIR>/config --prefix=${3RDPARTY_LIBS_DIR} --libdir=lib no-shared no-module no-tests no-docs no-apps # ${DEFAULT_CONFIGURE_OPTS}
      BUILD_COMMAND        ${3RDPARTY_MAKE} build_libs
      INSTALL_COMMAND      ""
      STEP_TARGETS         headers
      "${LIBOPENSSL_BYPRODUCTS}"
      )
    # The public headers are complete once build_generated writes the generated ones
    # (opensslv.h, configuration.h, ...) into the build tree; the rest are in the
    # sources. Engine compilation waits for this step rather than the whole library.
    externalproject_add_step(${LIBOPENSSL_TARGET} headers
      COMMAND   ${3RDPARTY_MAKE} build_generated
      COMMAND   ${CMAKE_COMMAND} -E make_directory ${3RDPARTY_INCLUDE_DIR}/openssl
      COMMAND   sh -c "cp -p <SOURCE_DIR>/include/openssl/*.h <BINARY_DIR>/include/openssl/*.h ${3RDPARTY_INCLUDE_DIR}/openssl/"
      WORKING_DIRECTORY <BINARY_DIR>
      COMMENT   "Generating OpenSSL headers"
      DEPENDEES configure
      DEPENDERS build
      )
    # unix-Makefile.tmpl does an unconditional "use Time::Piece", which minimal Perl
    # installs do not ship. Hang the check off the download step so that it follows the
    # rebuild decision: an installed libcrypto.a does not mean OpenSSL is reused, as it
    # may be left over from an older version that a changed URL is about to replace.
    # "\\n" keeps a literal \n here; a plain "\n" would break the generated makefile rule.
    string(CONCAT OPENSSL_PERL_CHECK
      "perl -MTime::Piece -e 1 2>/dev/null || (printf '%s\\n'"
      " 'Building OpenSSL 3.x requires Perl with the Time::Piece module, which the'"
      " 'current Perl installation does not provide.'"
      " '  Rocky/RHEL/CentOS : sudo dnf install -y perl-core (minimal: perl-Time-Piece)'"
      " '  Debian/Ubuntu     : sudo apt-get install -y perl'"
      " >&2 && exit 1)")
    externalproject_add_step(${LIBOPENSSL_TARGET} check_perl
      COMMAND   sh -c "${OPENSSL_PERL_CHECK}"
      COMMENT   "Checking Perl prerequisites for the OpenSSL build"
      DEPENDEES download
      DEPENDERS configure
      )
    list(APPEND EP_TARGETS ${LIBOPENSSL_TARGET}-headers)
  else(UNIX)
    set(LIBOPENSSL_LIBS ${WINDOWS_EXTERNAL_DIR}/openssl/lib/libssl.lib)
    list(APPEND LIBOPENSSL_LIBS ${WINDOWS_EXTERNAL_DIR}/openssl/lib/libcrypto.lib)
    list(APPEND LIBOPENSSL_LIBS Crypt32 Ws2_32)
    set(LIBOPENSSL_INCLUDES ${WINDOWS_EXTERNAL_DIR}/openssl/include)
  endif(UNIX)
else(WITH_LIOPENSSL STREQUAL "SYSTEM")
  if(UNIX)
    find_library(LIBOPENSSL_LIBS NAMES libssl.a libcrypto.a PATHS ${WITH_EXTERNAL_LIBS_PATH} ${WITH_LIBOPENSSL_ROOT_PATH}/lib REQUIRED)
    find_path(LIBOPENSSL_INCLUDES NAMES openssl/conf.h openssl/evp.h PATHS ${WITH_EXTERNAL_HEADERS_PATH} ${WITH_LIBOPENSSL_ROOT_PATH}/include REQUIRED)
    message(STATUS "Found openssl library: ${LIBOPENSSL_LIBS}")
    message(STATUS "Found openssl headers: ${LIBOPENSSL_INCLUDES}")
  endif(UNIX)
endif()
list(APPEND EP_INCLUDES ${LIBOPENSSL_INCLUDES})
list(APPEND EP_LIBS ${LIBOPENSSL_LIBS})

# WITH_LIBUNIXODBC can have multiple values with different meanings
# on Linux:
# * "EXTERNAL" - (default) builds unixODBC library from URL stored in ${WITH_LIBUNIXODBC_URL} uses the library created by the build
#
set(LIBUNIXODBC_TARGET libodbc)
if(WITH_LIBUNIXODBC STREQUAL "EXTERNAL")
  if(UNIX)
    #compile unixODBC library given an internet url to a unixODBC archive
    #e.g. https://github.com/lurcher/unixODBC/releases/download/2.3.14/unixODBC-2.3.14.tar.gz
    set(LIBUNIXODBC_LIBS ${3RDPARTY_LIBS_DIR}/lib/libodbc.so)
    set(LIBUNIXODBC_INCLUDES ${3RDPARTY_LIBS_DIR}/include)
    ADD_BY_PRODUCTS_VARIABLE ("LIBUNIXODBC" ${LIBUNIXODBC_LIBS})
    externalproject_add(${LIBUNIXODBC_TARGET}
      URL                  ${WITH_LIBUNIXODBC_URL}
      URL_HASH             ${WITH_LIBUNIXODBC_URL_HASH}
      LOG_CONFIGURE        TRUE
      LOG_BUILD            TRUE
      LOG_INSTALL          TRUE
      TIMEOUT              600
      DOWNLOAD_NO_PROGRESS 1
      CONFIGURE_COMMAND    <SOURCE_DIR>/configure --prefix=${3RDPARTY_LIBS_DIR} --disable-dependency-tracking --enable-readline=no # ${DEFAULT_CONFIGURE_OPTS}
      # CUBRID uses libodbc.so and the ODBC headers only: build the driver manager and
      # the convenience libraries it links, not the tools (isql, odbcinst, ...),
      # libodbccr or libodbcinst, and install only the library and the headers.
      BUILD_COMMAND        ${3RDPARTY_MAKE} -C extras
            COMMAND        ${3RDPARTY_MAKE} -C log
            COMMAND        ${3RDPARTY_MAKE} -C lst
            COMMAND        ${3RDPARTY_MAKE} -C ini
            COMMAND        ${3RDPARTY_MAKE} -C libltdl
            COMMAND        ${3RDPARTY_MAKE} -C odbcinst libodbcinstlc.la
            COMMAND        ${3RDPARTY_MAKE} -C DriverManager
      INSTALL_COMMAND      ${3RDPARTY_MAKE} -C DriverManager install
            COMMAND        ${3RDPARTY_MAKE} -C include install
      "${LIBUNIXODBC_BYPRODUCTS}"
      )
  endif(UNIX)
else(WITH_LIBUNIXODBC STREQUAL "EXTERNAL")
    message(FATAL_ERROR "Invalid WITH_LIBUNIXODBC option value ${WITH_LIBUNIXODBC}")
endif(WITH_LIBUNIXODBC STREQUAL "EXTERNAL")
# not in EP_INCLUDES: only the gateway targets include the ODBC headers

# rapidjson
set(RAPIDJSON_TARGET rapidjson)
# add to include directories
set(RAPIDJSON_INCLUDES ${3RDPARTY_LIBS_DIR}/Source/rapidjson/include)
set(RAPIDJSON_LIBS "")
ADD_BY_PRODUCTS_VARIABLE ("RAPIDJSON" ${RAPIDJSON_INCLUDES})
externalproject_add(${RAPIDJSON_TARGET}
  # tried URL but archive gets downloaded every time. URL_MD5 may help
  URL                  ${WITH_RAPIDJSON_URL}
  URL_HASH             ${WITH_RAPIDJSON_URL_HASH}
  LOG_CONFIGURE        TRUE
  LOG_BUILD            TRUE
  LOG_INSTALL          TRUE
  TIMEOUT              600
  DOWNLOAD_NO_PROGRESS 1
  # header-only: CUBRID reads include/ from the extracted sources
  CONFIGURE_COMMAND    ""
  BUILD_COMMAND        ""
  INSTALL_COMMAND      ""
  "${RAPIDJSON_BYPRODUCTS}"
)

# add to external project targets
list(APPEND EP_TARGETS ${RAPIDJSON_TARGET})
list(APPEND EP_INCLUDES ${RAPIDJSON_INCLUDES})

# RE2
set(RE2_TARGET re2)
if(WITH_RE2 STREQUAL "EXTERNAL")
  if(UNIX)
    set(RE2_INCLUDES ${3RDPARTY_LIBS_DIR}/Source/re2)
    set(RE2_LIBS ${3RDPARTY_LIBS_DIR}/Source/re2/obj/libre2.a)
    ADD_BY_PRODUCTS_VARIABLE ("RE2" ${RE2_LIBS})
    externalproject_add(${RE2_TARGET}
      URL                  ${WITH_RE2_URL}
      URL_HASH             ${WITH_RE2_URL_HASH}
      TIMEOUT              600
      LOG_BUILD            TRUE
      DOWNLOAD_NO_PROGRESS 1
      CONFIGURE_COMMAND ""        # no configure
      BUILD_IN_SOURCE true        # re2 Makefile is designed to run locally
      # no append hook, so restate the level from the Makefile's "CXXFLAGS ?= -O3 -g".
      # No CFLAGS: re2 has no C sources and its Makefile never reads CFLAGS.
      # obj/libre2.a only: the default target also builds the shared library.
      BUILD_COMMAND ${3RDPARTY_MAKE} "CXXFLAGS=-O3 ${3RDPARTY_COMMON_FLAGS}" obj/libre2.a
      INSTALL_COMMAND ""
      STEP_TARGETS download
      "${RE2_BYPRODUCTS}"
    )
    list(APPEND EP_TARGETS ${RE2_TARGET}-download)
  else(UNIX)
    set(RE2_INCLUDES ${WINDOWS_EXTERNAL_DIR}/RE2/include)
    set(RE2_LIBS ${WINDOWS_EXTERNAL_DIR}/RE2/lib/re2.lib)
    set(RE2_DLL ${WINDOWS_EXTERNAL_DIR}/RE2/bin/re2.dll)
    add_custom_target(${RE2_TARGET}
      COMMAND ${CMAKE_COMMAND} -E echo "  copying ${RE2_TARGET} to ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/re2.dll"
      COMMAND ${CMAKE_COMMAND} -E copy ${RE2_DLL} ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/re2.dll
    )
    list(APPEND EP_TARGETS ${RE2_TARGET})
  endif(UNIX)
else(WITH_RE2 STREQUAL "EXTERNAL")
  message(FATAL_ERROR "Invalid WITH_RE2 option value ${WITH_RE2}")
endif()
list(APPEND EP_LIBS ${RE2_LIBS})
list(APPEND EP_INCLUDES ${RE2_INCLUDES})

# libTBB
set(LIBTBB_TARGET libtbb)
if(WITH_LIBTBB STREQUAL "EXTERNAL")
  if(UNIX)
    #compile TBB library given an internet url to a TBB archive
    #e.g. https://github.com/oneapi-src/oneTBB/archive/refs/tags/v2021.11.0.tar.gz
    # TBB_OUTPUT_DIR_BASE fixes the output directory, which otherwise names the compiler and its version.
    set(LIBTBB_LIBS ${3RDPARTY_LIBS_DIR}/Source/libtbb/tbb_release/libtbb.a)
    set(LIBTBB_INCLUDES ${3RDPARTY_LIBS_DIR}/Source/libtbb/include ${3RDPARTY_LIBS_DIR}/Source/libtbb/include/tbb ${3RDPARTY_LIBS_DIR}/Source/libtbb/include/oneapi ${3RDPARTY_LIBS_DIR}/Source/libtbb/include/oneapi/tbb ${3RDPARTY_LIBS_DIR}/Source/libtbb/include/oneapi/tbb/detail)
    # TBB_STRICT adds -Werror. GCC 13 and later give a false -Wstringop-overflow in TBB v2021.11.0.
    set(LIBTBB_CONFIGURE -DCMAKE_INSTALL_PREFIX=${3RDPARTY_LIBS_DIR} -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_CXX_FLAGS=-DTBB_ALLOCATOR_TRAITS_BROKEN -D__TBB_DYNAMIC_LOAD_ENABLED=0 -DTBB_STRICT=OFF -DTBBMALLOC_BUILD=OFF -DTBBMALLOC_PROXY_BUILD=OFF -DTBB_TEST=OFF -DTBB_ENABLE_IPO=OFF -DBUILD_SHARED_LIBS=OFF -DCMAKE_BUILD_TYPE=Release -DTBB_OUTPUT_DIR_BASE=tbb)
    ADD_BY_PRODUCTS_VARIABLE ("LIBTBB" ${LIBTBB_LIBS})
    externalproject_add(${LIBTBB_TARGET}
      URL                  ${WITH_LIBTBB_URL}
      URL_HASH             ${WITH_LIBTBB_URL_HASH}
      LOG_CONFIGURE        TRUE
      LOG_BUILD            TRUE
      LOG_INSTALL          TRUE
      TIMEOUT              600
      DOWNLOAD_NO_PROGRESS 1
      CONFIGURE_COMMAND    ${CMAKE_COMMAND} ${LIBTBB_CONFIGURE}
      BUILD_IN_SOURCE      TRUE
      BUILD_COMMAND        make -j${3RDPARTY_NPROC} tbb
      INSTALL_COMMAND      ""
      STEP_TARGETS         download
      "${LIBTBB_BYPRODUCTS}"
    )

    list(APPEND TBB_TARGETS ${LIBTBB_TARGET}-download)
    list(APPEND TBB_INCLUDES ${LIBTBB_INCLUDES})
    list(APPEND TBB_LIBS ${LIBTBB_LIBS})
  endif(UNIX)
endif()

# [FIXME!] Expose variables for other CMakeLists
set (EP_TARGETS ${EP_TARGETS} PARENT_SCOPE)
set (EP_LIBS ${EP_LIBS} PARENT_SCOPE)
set (EP_INCLUDES ${EP_INCLUDES} PARENT_SCOPE)

# TODO: EP_TARGETS, EP_LIBS, and EP_INCLUDES are currently linked across all targets.
# However, TBB is only required on the server side and should only be linked to libcubrid.so.
# To achieve this, TBB has been separated into a distinct list to ensure exclusive linking with libcubrid.so.
# Going forward, directories and libraries strictly used on the server side should be categorized
# under the EP_SERVER_XXX section.
set (TBB_TARGETS ${TBB_TARGETS} PARENT_SCOPE)
set (TBB_INCLUDES ${TBB_INCLUDES} PARENT_SCOPE)
set (TBB_LIBS ${TBB_LIBS} PARENT_SCOPE)

# Expose targets for sa - FIXME better solutions
if(UNIX)
expose_3rdparty_variable(LIBEDIT)
expose_3rdparty_variable(LIBNCURSES)
endif(UNIX)

expose_3rdparty_variable(LIBEXPAT)
expose_3rdparty_variable(LZ4)
expose_3rdparty_variable(LIBOPENSSL)
expose_3rdparty_variable(LIBUNIXODBC)
expose_3rdparty_variable(RAPIDJSON)
expose_3rdparty_variable(RE2)
expose_3rdparty_variable(LIBTBB)
