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

file(GLOB UPGRADE_SQL_FILES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/v*_to_v*.sql"
  )

set(SYSMETA_VERSION_HEADER "${CMAKE_SOURCE_DIR}/src/object/system_metadata_version.h")

# CONFIGURE_DEPENDS rebuilds on add/remove only; track edits explicitly.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${UPGRADE_SQL_FILES} ${SYSMETA_VERSION_HEADER})

file(STRINGS "${SYSMETA_VERSION_HEADER}" SYSMETA_VERSION_LINE REGEX "^#define SYSTEM_METADATA_VERSION ")
if(SYSMETA_VERSION_LINE MATCHES "^#define SYSTEM_METADATA_VERSION +([0-9]+)$")
  set(SYSMETA_VERSION ${CMAKE_MATCH_1})
else()
  message(FATAL_ERROR "Failed to parse SYSTEM_METADATA_VERSION from ${SYSMETA_VERSION_HEADER}")
endif()

math(EXPR RELEASE_VERSION "${CUBRID_MAJOR_VERSION} * 1000 + ${CUBRID_MINOR_VERSION} * 100 + ${CUBRID_PATCH_VERSION}")
if(SYSMETA_VERSION GREATER RELEASE_VERSION)
  message(FATAL_ERROR "SYSTEM_METADATA_VERSION ${SYSMETA_VERSION} is above the release version ${RELEASE_VERSION}")
endif()

list(SORT UPGRADE_SQL_FILES COMPARE NATURAL)

set(ENC_FILES)
set(UPGRADE_CHECKSUM_ENTRIES)
# 11.5.0 is the first release numbered this way
set(EXPECTED_FROM 11500)

foreach(SQL ${UPGRADE_SQL_FILES})
  get_filename_component(NAME ${SQL} NAME_WE)

  if(NOT NAME MATCHES "^v([0-9][0-9][0-9][0-9][0-9])_to_v([0-9][0-9][0-9][0-9][0-9])$")
    message(FATAL_ERROR "Upgrade SQL filename '${NAME}.sql' does not match v<NNNNN>_to_v<NNNNN>.sql pattern")
  endif()

  set(_FROM ${CMAKE_MATCH_1})
  set(_TO ${CMAKE_MATCH_2})
  math(EXPR _FROM_PATCH "${_FROM} % 100")
  math(EXPR _TO_PATCH "${_TO} % 100")
  if(NOT _FROM_PATCH EQUAL 0 OR NOT _TO_PATCH EQUAL 0)
    message(FATAL_ERROR "Upgrade SQL ${NAME}.sql must go between minor releases (<major><minor>00)")
  endif()

  if(NOT _FROM EQUAL EXPECTED_FROM OR NOT _TO GREATER _FROM)
    message(FATAL_ERROR "Upgrade chain hole: expected v${EXPECTED_FROM}_to_v<higher minor>, got ${NAME}.sql")
  endif()

  set(ENC "${CMAKE_CURRENT_BINARY_DIR}/${NAME}.sql.enc")

  file(READ "${SQL}" HEX_ENCODED HEX)
  file(WRITE "${ENC}" "${HEX_ENCODED}")
  file(SHA256 "${SQL}" HASH)

  list(APPEND ENC_FILES "${ENC}")
  string(APPEND UPGRADE_CHECKSUM_ENTRIES "  \"${HASH}\",\n")

  set(EXPECTED_FROM ${_TO})
endforeach()

math(EXPR SYSMETA_MINOR_LINE "${SYSMETA_VERSION} - ${SYSMETA_VERSION} % 100")
if(NOT EXPECTED_FROM EQUAL SYSMETA_MINOR_LINE)
  message(FATAL_ERROR "Upgrade chain ends at ${EXPECTED_FROM}, not at the minor line ${SYSMETA_MINOR_LINE} of SYSTEM_METADATA_VERSION")
endif()

list(LENGTH UPGRADE_SQL_FILES UPGRADE_SCRIPT_COUNT_VAL)

if(UPGRADE_SCRIPT_COUNT_VAL EQUAL 0)
  # GCC -Werror=array-bounds rejects indexing a zero-length array, and -Werror=nonnull
  # rejects a NULL placeholder reaching strcmp; use empty string as a benign placeholder.
  set(UPGRADE_CHECKSUM_ENTRIES "  \"\",\n")
endif()

configure_file(upgrade_checksums.h.cmake ${CMAKE_BINARY_DIR}/upgrade_checksums.h @ONLY)

if(ENC_FILES)
  install(FILES ${ENC_FILES}
    DESTINATION ${CUBRID_DATADIR}/upgrade
    PERMISSIONS OWNER_READ GROUP_READ WORLD_READ
    )
endif()

# Debug-only: per-PR scripts staged in internal/, later merged into the versioned scripts.
if(BUILD_TYPE MATCHES "debug")
  file(GLOB INTERNAL_SQL_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/internal/*.sql"
    )

  if(INTERNAL_SQL_FILES)
    install(FILES ${INTERNAL_SQL_FILES}
      DESTINATION ${CUBRID_DATADIR}/upgrade/internal
      PERMISSIONS OWNER_READ GROUP_READ WORLD_READ
      )
  endif()
endif()
