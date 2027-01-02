#!/bin/bash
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

set -euo pipefail

# Build-time gate for libcubrid.so (SERVER_MODE):
# Verifies every .c/.cpp source in SOURCES_FILE includes memory_wrapper.hpp
# as its last #include (ignoring strict_warnings_(on|off).hpp, CBRD-25966).
# Compatible with CentOS 6 bash 4.1.2 and gawk 3.1.7; requires no compiler.

SRC_DIR="${1:?SRC_DIR required}"
SOURCES_FILE="${2:?SOURCES_FILE required}"

if [ ! -d "$SRC_DIR" ]; then
  echo "ERROR: SRC_DIR does not exist: $SRC_DIR" >&2
  exit 1
fi
if [ ! -f "$SOURCES_FILE" ]; then
  echo "ERROR: SOURCES_FILE does not exist: $SOURCES_FILE" >&2
  exit 1
fi

SRC_DIR="${SRC_DIR%/}"

checked=0
skipped=0
failed=0

while IFS= read -r raw_path || [ -n "$raw_path" ]; do
  [ -z "$raw_path" ] && continue

  case "$raw_path" in
    *.c|*.cpp|*.C|*.CPP)
      ;;
    *)
      continue
      ;;
  esac

  case "$raw_path" in
    "$SRC_DIR"/*)
      rel="${raw_path#$SRC_DIR/}"
      full="$raw_path"
      ;;
    /*)
      rel="$raw_path"
      full="$raw_path"
      ;;
    *)
      rel="$raw_path"
      full="$SRC_DIR/$raw_path"
      ;;
  esac

  base="$(basename "$rel")"

  # Explicit exceptions:
  # - memory_wrapper.cpp defines the replaced global operator new/delete itself.
  # - memory_monitor_sr.cpp and memory_monitor_api.cpp implement the memory monitor (mmon_untracked).
  # - load_grammar.cpp and load_lexer.cpp are generated in the build dir (checked by malloc symbol gate).
  case "$rel" in
    src/base/memory_wrapper.cpp|src/base/memory_monitor_sr.cpp|src/base/memory_monitor_api.cpp)
      skipped=$((skipped + 1))
      continue
      ;;
  esac
  case "$base" in
    load_grammar.cpp|load_lexer.cpp)
      skipped=$((skipped + 1))
      continue
      ;;
  esac

  if [ ! -f "$full" ]; then
    echo "ERROR: server source does not exist: $rel" >&2
    failed=1
    continue
  fi

  checked=$((checked + 1))

  reason="$(awk '
    /^[[:space:]]*#[[:space:]]*include[[:space:]]/ {
      if ($0 ~ /strict_warnings_(on|off)\.hpp/) {
        next
      }
      last_ln = NR
      last_txt = $0
      if ($0 ~ /"memory_wrapper\.hpp"/) {
        wrap_ln = NR
      }
    }
    END {
      if (wrap_ln == 0) {
        print "missing #include \"memory_wrapper.hpp\""
      } else if (wrap_ln != last_ln) {
        gsub(/^[[:space:]]+/, "", last_txt)
        print "memory_wrapper.hpp at line " wrap_ln " is not the last include (last at line " last_ln ": " last_txt ")"
      }
    }
  ' "$full")"

  if [ -n "$reason" ]; then
    echo "ERROR: server_wrapper_include: $rel: $reason" >&2
    failed=1
  fi
done < "$SOURCES_FILE"

if [ "$checked" -eq 0 ]; then
  echo "ERROR: no server source files checked from $SOURCES_FILE" >&2
  exit 1
fi

if [ "$failed" -ne 0 ]; then
  echo "HINT: Add '#include \"memory_wrapper.hpp\"' as the last include with '// XXX: SHOULD BE THE LAST INCLUDE HEADER' directly above it." >&2
  exit 1
fi

echo "server_wrapper_include: OK ($checked sources checked, $skipped exceptions)"
