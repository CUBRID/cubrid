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

# Post-build gate for libcubrid.so (SERVER_MODE):
# Checks every .o file under OBJ_DIR with a single `nm -u -A` pass + `awk` for
# forbidden libc/C++ allocation symbols, and rejects unused allowlist rows.
# Only exact object paths listed in ALLOWLIST are permitted for the listed group.

OBJ_DIR="${1:?OBJ_DIR required}"
ALLOWLIST="${2:?ALLOWLIST required}"
BUILD_TYPE="${3:-Release}"

BUILD_TYPE_LOWER="$(printf '%s' "$BUILD_TYPE" | tr '[:upper:]' '[:lower:]')"
case "$BUILD_TYPE_LOWER" in
  release|relwithdebinfo|minsizerel)
    IS_DEBUG=0
    ;;
  *)
    IS_DEBUG=1
    ;;
esac

if [ ! -d "$OBJ_DIR" ]; then
  echo "ERROR: OBJ_DIR does not exist: $OBJ_DIR" >&2
  exit 1
fi
if [ ! -f "$ALLOWLIST" ]; then
  echo "ERROR: ALLOWLIST does not exist: $ALLOWLIST" >&2
  exit 1
fi

OBJ_DIR="${OBJ_DIR%/}"

OBJ_COUNT=$(find "$OBJ_DIR" -name '*.o' -print | wc -l)
OBJ_COUNT=$((OBJ_COUNT + 0))
if [ "$OBJ_COUNT" -eq 0 ]; then
  echo "ERROR: no .o object files found under OBJ_DIR: $OBJ_DIR" >&2
  exit 1
fi

AWK_SCRIPT='
BEGIN {
  malloc_re = "^(malloc|calloc|realloc|strdup|strndup|free|posix_memalign|aligned_alloc|valloc|memalign|asprintf|vasprintf|getline|getdelim|open_memstream|scandir|get_current_dir_name|cub_alloc|cub_calloc|cub_realloc|cub_strdup|cub_free|cub_aligned_alloc)$"
  new_re = "^(_Znwm|_Znam|_ZnwmSt11align_val_t|_ZnamSt11align_val_t|_ZnwmRKSt9nothrow_t|_ZnamRKSt9nothrow_t|_ZnwmSt11align_val_tRKSt9nothrow_t|_ZnamSt11align_val_tRKSt9nothrow_t)$"
  abort_exit = 0
  bad_count = 0
}
FNR == NR && FILENAME == allow_file {
  if ($0 ~ /^[[:space:]]*$/ || $0 ~ /^#/) {
    next
  }
  n = split($0, a, "\t")
  rel_obj = a[1]
  group = a[2]
  max_size = a[3]
  reason = a[4]
  if (n < 4 || rel_obj == "" || group == "" || max_size == "" || reason == "") {
    print "ERROR: malformed allowlist row: " $0 > "/dev/stderr"
    abort_exit = 1
    exit 1
  }
  if (rel_obj in allow_grp) {
    print "ERROR: duplicate allowlist row: " rel_obj > "/dev/stderr"
    abort_exit = 1
    exit 1
  }
  if (group == "malloc") {
    allow_m[rel_obj] = 1
  } else if (group == "new") {
    allow_n[rel_obj] = 1
  } else if (group == "both") {
    allow_m[rel_obj] = 1
    allow_n[rel_obj] = 1
  } else if (group == "debug_new") {
    if (is_debug) {
      allow_n[rel_obj] = 1
    }
  } else if (group == "debug_both") {
    if (is_debug) {
      allow_m[rel_obj] = 1
      allow_n[rel_obj] = 1
    }
  } else if (group == "malloc+debug_new") {
    allow_m[rel_obj] = 1
    if (is_debug) {
      allow_n[rel_obj] = 1
    }
  } else {
    print "ERROR: unknown allowlist group \x27" group "\x27 for " rel_obj > "/dev/stderr"
    abort_exit = 1
    exit 1
  }
  allow_grp[rel_obj] = group
  allow_order[++allow_cnt] = rel_obj
  next
}
{
  colon = index($0, ":")
  if (colon == 0) {
    next
  }
  path = substr($0, 1, colon - 1)
  if (index(path, prefix) == 1) {
    rel = substr(path, length(prefix) + 1)
  } else {
    rel = path
  }
  sym = $NF
  sub(/@.*/, "", sym)
  if (sym ~ malloc_re) {
    seen_m[rel] = 1
    if (!(rel in allow_m)) {
      key = rel SUBSEP "m" SUBSEP sym
      if (!(key in bad_seen)) {
        bad_seen[key] = 1
        bad_m[rel] = (rel in bad_m) ? (bad_m[rel] "," sym) : sym
        if (!(rel in bad_objs)) {
          bad_objs[rel] = 1
          bad_list[++bad_count] = rel
        }
      }
    }
  } else if (sym ~ new_re) {
    seen_n[rel] = 1
    if (!(rel in allow_n)) {
      key = rel SUBSEP "n" SUBSEP sym
      if (!(key in bad_seen)) {
        bad_seen[key] = 1
        bad_n[rel] = (rel in bad_n) ? (bad_n[rel] "," sym) : sym
        if (!(rel in bad_objs)) {
          bad_objs[rel] = 1
          bad_list[++bad_count] = rel
        }
      }
    }
  }
}
END {
  if (abort_exit) {
    exit 1
  }
  fail = 0
  if (bad_count > 0) {
    fail = 1
    for (i = 1; i <= bad_count; i++) {
      rel = bad_list[i]
      print "ERROR: forbidden allocation symbol(s) in server object: " rel > "/dev/stderr"
      if (rel in bad_m) {
        print "  malloc-family: " bad_m[rel] > "/dev/stderr"
      }
      if (rel in bad_n) {
        print "  operator-new:  " bad_n[rel] > "/dev/stderr"
      }
    }
    print "HINT: Use an owner allocator instead:" > "/dev/stderr"
    print "  - thread/request: db_private_alloc/realloc/free" > "/dev/stderr"
    print "  - query context:  workmem_qctx_alloc" > "/dev/stderr"
    print "  - session:        workmem_session_alloc" > "/dev/stderr"
    print "  - shared:         shmem_alloc/calloc/realloc/strdup/free/new/delete" > "/dev/stderr"
    print "  - containers:     cubmem::vector/string/deque/map/unordered_map with heap_id" > "/dev/stderr"
    print "  - audited libc:   cub_sys_* (..., reason) in cubrid/server_alloc_allowlist.txt" > "/dev/stderr"
  }
  mode_name = is_debug ? "debug" : "release"
  for (i = 1; i <= allow_cnt; i++) {
    obj = allow_order[i]
    grp = allow_grp[obj]
    m = (obj in seen_m) ? 1 : 0
    n = (obj in seen_n) ? 1 : 0
    unused = 0
    if (grp == "malloc" && !m) {
      unused = 1
    } else if (grp == "new" && !n) {
      unused = 1
    } else if (grp == "both" && (!m || !n)) {
      unused = 1
    } else if (grp == "debug_new" && is_debug && !n) {
      unused = 1
    } else if (grp == "debug_both" && is_debug && (!m || !n)) {
      unused = 1
    } else if (grp == "malloc+debug_new" && (!m || (is_debug && !n))) {
      unused = 1
    }
    if (unused) {
      fail = 1
      print "ERROR: unused allowlist row (" mode_name "): " obj " (group=" grp ", seen_malloc=" m ", seen_new=" n ")" > "/dev/stderr"
    }
  }
  if (fail) {
    exit 1
  }
}
'

set +e
find "$OBJ_DIR" -name '*.o' -print0 \
  | LC_ALL=C sort -z \
  | xargs -0 nm -u -A \
  | awk -v prefix="$OBJ_DIR/" -v is_debug="$IS_DEBUG" -v allow_file="$ALLOWLIST" "$AWK_SCRIPT" "$ALLOWLIST" -
pipe_rc=("${PIPESTATUS[@]}")
set -e

if [ "${pipe_rc[3]}" -ne 0 ]; then
  exit "${pipe_rc[3]}"
fi
if [ "${pipe_rc[0]}" -ne 0 ] && [ "${pipe_rc[0]}" -ne 141 ]; then
  echo "ERROR: find failed (exit ${pipe_rc[0]})" >&2
  exit 1
fi
if [ "${pipe_rc[1]}" -ne 0 ] && [ "${pipe_rc[1]}" -ne 141 ]; then
  echo "ERROR: sort failed (exit ${pipe_rc[1]})" >&2
  exit 1
fi
if [ "${pipe_rc[2]}" -ne 0 ] && [ "${pipe_rc[2]}" -ne 141 ]; then
  echo "ERROR: nm -u -A failed (exit ${pipe_rc[2]})" >&2
  exit 1
fi

echo "server_alloc_symbols: OK ($OBJ_COUNT objects checked)"
