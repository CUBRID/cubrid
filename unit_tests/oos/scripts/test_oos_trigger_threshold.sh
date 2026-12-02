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

work_dir=$(mktemp -d "${TMPDIR:-/tmp}/oos-threshold.XXXXXX")
trap 'rm -rf "${work_dir:?}"' EXIT
export CUBRID_DATABASES="$work_dir/registry"
export CUBRID_CONF_FILE="$work_dir/cubrid.conf"
export CUBRID_TMP="$work_dir/tmp"
unset CUBRID_OOS_TRIGGER_THRESHOLD
mkdir -p "$CUBRID_DATABASES" "$CUBRID_TMP" "$work_dir/db4k" "$work_dir/db16k"

fail ()
{
  cat "$work_dir/output" >&2
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

configure ()
{
  printf '[common]\noos_trigger_threshold=%s\n' "$1" > "$CUBRID_CONF_FILE"
}

query ()
{
  csql -S -u dba -c "$2" "$1" < /dev/null > "$work_dir/output" 2>&1
}

select_db ()
{
  query "$1" 'select count (*) from db_root' || fail "$1 did not open with threshold $2"
}

expect_refused ()
{
  local rc=0
  query "$1" "$2" || rc=$?
  [ "$rc" -ne 0 ] && [ "$rc" -lt 128 ] || fail "$3 returned $rc instead of a normal error"
  grep -qi 'oos_trigger_threshold' "$work_dir/output" || fail "$3 did not name the parameter"
}

# startup: the accepted range per page size. system: system-class rows and restoredb.
case "${1:-startup}" in
  startup)
    configure 3948
    cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb rejected threshold 3948 on a 4K database'

    for value in 0 988 3948; do
      configure "$value"
      select_db oos_threshold_4k "$value"
    done

    for value in 1 24 25 987 3949 4096 4K 16385 -1 malformed 8192; do
      configure "$value"
      expect_refused oos_threshold_4k 'select count (*) from db_root' "threshold $value"
    done

    configure 0
    select_db oos_threshold_4k 0
    expect_refused oos_threshold_4k "SET SYSTEM PARAMETERS 'oos_trigger_threshold=988'" 'static SET'
    select_db oos_threshold_4k 0

    cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size=16K \
      -F "$work_dir/db16k" oos_threshold_16k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb failed on a 16K database'
    for value in 4060 8192 16236; do
      configure "$value"
      select_db oos_threshold_16k "$value"
    done
    for value in 4059 16237; do
      configure "$value"
      expect_refused oos_threshold_16k 'select count (*) from db_root' "threshold $value on 16K"
    done
    printf 'PASS: OOS threshold startup validation\n'
    ;;
  system)
    configure 0
    cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb failed on a 4K database'
    # System-class rows keep the automatic target. A _db_serial row whose comment moved to OOS must not grow back in
    # place when the threshold is raised; NEXT VALUE rewrites the row in place on a page that is full again.
    serial_sql="$work_dir/serial.sql"
    : > "$serial_sql"
    for i in $(seq 1 40); do
      comment=$(od -An -vtx1 -N500 /dev/urandom | tr -d ' \n')
    printf "create serial sl%d nocache comment '%s';\nselect sl%d.next_value;\n" "$i" "$comment" "$i" >> "$serial_sql"
    done
    for i in $(seq 1 750); do
    printf 'create serial ss%d nocache;\n' "$i" >> "$serial_sql"
    done
    csql -S -u dba -i "$serial_sql" oos_threshold_4k < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'could not create the serials'
    configure 3948
    : > "$serial_sql"
    for i in $(seq 1 40); do
    printf 'select sl%d.next_value;\n' "$i" >> "$serial_sql"
    done
    csql -S -u dba -i "$serial_sql" oos_threshold_4k < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'NEXT VALUE failed after the threshold was raised'
    [ "$(grep -cE '^ +2 *$' "$work_dir/output")" -eq 40 ] \
      || fail 'NEXT VALUE did not return the second value of every serial'
    cubrid checkdb -S oos_threshold_4k < /dev/null > "$work_dir/output" 2>&1 || fail 'checkdb failed after NEXT VALUE'
    configure 0

    # restoredb lays out no records, so it must not stop on the threshold after it has overwritten the volumes.
    query oos_threshold_4k 'create table t_restore (a int); insert into t_restore values (1)' \
      || fail 'could not create t_restore'
    mkdir -p "$work_dir/backup"
    cubrid backupdb -S -D "$work_dir/backup" oos_threshold_4k < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'backupdb failed'
    query oos_threshold_4k 'insert into t_restore values (2); insert into t_restore values (3)' \
      || fail 'could not insert after the backup'
    configure 3949
    cubrid restoredb -B "$work_dir/backup" oos_threshold_4k < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'restoredb stopped on an out-of-range threshold'
    expect_refused oos_threshold_4k 'select count (*) from t_restore' 'threshold 3949 after restoredb'
    configure 0
    query oos_threshold_4k 'select count (*) from t_restore' || fail 'could not read t_restore after restoredb'
    grep -qE '^ +3 *$' "$work_dir/output" || fail 'restoredb did not restore the rows committed after the backup'
    printf 'PASS: OOS threshold system-class and restore checks\n'
    ;;
  replace)
    # createdb -r must check the threshold against the page size of the new database before it removes the database
    # it replaces (CBRD-28268).
    configure 0
    cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb failed on a 4K database'
    query oos_threshold_4k 'create table t_keep (a int); insert into t_keep values (7)' || fail 'could not create t_keep'
    cp "$CUBRID_DATABASES/databases.txt" "$work_dir/databases.txt.before"

    # [common] 3949, and 3949 in the [@oos_threshold_4k] section that overrides [common] 0.
    for conf in '[common]\noos_trigger_threshold=3949\n' \
      '[common]\noos_trigger_threshold=0\n[@oos_threshold_4k]\noos_trigger_threshold=3949\n'; do
      printf "$conf" > "$CUBRID_CONF_FILE"
      rc=0
      cubrid createdb -r --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
        -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 || rc=$?
      [ "$rc" -ne 0 ] && [ "$rc" -lt 128 ] || fail "createdb -r with threshold 3949 returned $rc instead of a normal error"
      grep -qi 'oos_trigger_threshold' "$work_dir/output" || fail 'createdb -r did not name the parameter'
      cmp -s "$CUBRID_DATABASES/databases.txt" "$work_dir/databases.txt.before" \
        || fail 'createdb -r changed databases.txt although it failed'
      configure 0
      query oos_threshold_4k 'select a from t_keep' || fail 'the database createdb -r failed to replace did not open'
      grep -qE '^ +7 *$' "$work_dir/output" || fail 'the database createdb -r failed to replace lost its rows'
    done

    # Without -r, createdb is refused before it creates anything or registers the database. Each value is one past
    # a bound of its page size: 4K 988..3948, 8K 2012..8044, 16K 4060..16236.
    mkdir -p "$work_dir/dbnew"
    for case in 4K:987 4K:3949 8K:2011 8K:8045 16K:4059 16K:16237; do
      configure "${case#*:}"
      rc=0
      cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size="${case%%:*}" \
        -F "$work_dir/dbnew" oos_threshold_new en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 || rc=$?
      [ "$rc" -ne 0 ] && [ "$rc" -lt 128 ] || fail "createdb with threshold $case returned $rc instead of a normal error"
      grep -qi 'oos_trigger_threshold' "$work_dir/output" || fail "createdb with threshold $case did not name the parameter"
      cmp -s "$CUBRID_DATABASES/databases.txt" "$work_dir/databases.txt.before" \
        || fail "createdb with threshold $case changed databases.txt although it failed"
    done

    # Removing the old database reloads the system parameters. It must keep the [@oos_threshold_4k] value 2000,
    # which is in range for 4K pages, instead of the [common] value 8192 that is not.
    printf '[common]\noos_trigger_threshold=8192\n[@oos_threshold_4k]\noos_trigger_threshold=2000\n' \
      > "$CUBRID_CONF_FILE"
    cubrid createdb -r --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb -r used [common] instead of [@oos_threshold_4k] after it removed the old database'
    select_db oos_threshold_4k '2000 from [@oos_threshold_4k]'
    query oos_threshold_4k 'create table t_keep (a int); insert into t_keep values (7)' \
      || fail 'could not create t_keep again'

    # The range is that of the new page size, not that of the database being replaced: 8192 is out of range for 4K
    # pages but in range for 16K pages. So are the other parameters: index_scan_oid_buffer_size=256K is 16 pages of
    # 16K, the most it may be, and 64 pages of 4K.
    printf '[common]\noos_trigger_threshold=8192\n[@oos_threshold_4k]\nindex_scan_oid_buffer_size=256K\n' \
      > "$CUBRID_CONF_FILE"
    cubrid createdb -r --db-volume-size=20M --log-volume-size=20M --db-page-size=16K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
      || fail 'createdb -r rejected parameters valid for a 16K database replacing a 4K one'
    select_db oos_threshold_4k '8192 and index_scan_oid_buffer_size=256K'
    query oos_threshold_4k 'select count (*) from db_class where class_name = '"'"'t_keep'"'"'' \
      || fail 'could not query the replaced database'
    grep -qE '^ +0 *$' "$work_dir/output" || fail 'createdb -r did not replace the database'
    query oos_threshold_4k 'create table t_keep (a int); insert into t_keep values (16)' \
      || fail 'could not create t_keep in the 16K database'

    # The other way, 256K is out of range for 4K pages: createdb -r stops before it removes the 16K database.
    printf '[common]\noos_trigger_threshold=0\n[@oos_threshold_4k]\nindex_scan_oid_buffer_size=256K\n' \
      > "$CUBRID_CONF_FILE"
    rc=0
    cubrid createdb -r --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
      -F "$work_dir/db4k" oos_threshold_4k en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 || rc=$?
    [ "$rc" -ne 0 ] && [ "$rc" -lt 128 ] \
      || fail "createdb -r with index_scan_oid_buffer_size=256K on 4K returned $rc instead of a normal error"
    grep -qi 'index_scan_oid_buffer_size' "$work_dir/output" || fail 'createdb -r did not name index_scan_oid_buffer_size'
    query oos_threshold_4k 'select a from t_keep' || fail 'the 16K database createdb -r failed to replace did not open'
    grep -qE '^ +16 *$' "$work_dir/output" || fail 'the 16K database createdb -r failed to replace lost its rows'
    printf 'PASS: OOS threshold createdb -r checks\n'
    ;;
  copy)
    # copydb -r deletes the target and then restarts the source. The source must restart with its own parameters,
    # not with those of the target it deleted: 8192 for oos_threshold_dst is out of range for the 4K source.
    configure 0
    for db in src dst; do
      mkdir -p "$work_dir/$db"
      cubrid createdb --db-volume-size=20M --log-volume-size=20M --db-page-size=4K \
        -F "$work_dir/$db" "oos_threshold_$db" en_US.utf8 < /dev/null > "$work_dir/output" 2>&1 \
        || fail "createdb failed on oos_threshold_$db"
    done
    query oos_threshold_src 'create table t_copy (a int); insert into t_copy values (5)' || fail 'could not create t_copy'
    printf '[common]\noos_trigger_threshold=0\n[@oos_threshold_src]\noos_trigger_threshold=2000\n[@oos_threshold_dst]\noos_trigger_threshold=8192\n' \
      > "$CUBRID_CONF_FILE"
    cubrid copydb -r -F "$work_dir/dst" -L "$work_dir/dst" oos_threshold_src oos_threshold_dst \
      < /dev/null > "$work_dir/output" 2>&1 || fail 'copydb -r failed to restart the source after it deleted the target'
    configure 0
    query oos_threshold_dst 'select a from t_copy' || fail 'the copied database did not open'
    grep -qE '^ +5 *$' "$work_dir/output" || fail 'the copied database does not have the rows of the source'
    printf 'PASS: OOS threshold copydb -r checks\n'
    ;;
  *)
    printf 'usage: %s [startup|system|replace|copy]\n' "$0" >&2
    exit 2
    ;;
esac
