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

# Creates the tables test_oos_update_reuse_server updates in unittestdb, one per case, so that one case's
# garbage never shows in another's OOS file. That binary boots the database in SERVER_MODE without a client and
# cannot run DDL, so the rows that must live in a partition or predate a representation change are inserted here.
# BIT VARYING values are stored as given; a long VARCHAR of repeated characters would be compressed inline.

set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$script_dir/oos_db_common.sh"

oos_require_env

columns="id INT PRIMARY KEY, k INT, c1 BIT VARYING, c2 BIT VARYING"
sql=""
for table in t_reuse_inline t_reuse_mixed t_reuse_vacuum t_reuse_snapshot t_reuse_savepoint t_reuse_savepoint_repl \
	     t_reuse_abort t_reuse_repl t_reuse_repl_savepoint t_reuse_repl_flush_mark t_reuse_inplace t_reuse_incr \
	     t_reuse_incr_repl t_reuse_inplace_snapshot t_reuse_delete_snapshot; do
  sql+="DROP TABLE IF EXISTS $table; CREATE TABLE $table ($columns); "
done
row="(1, 0, REPEAT (X'A1', 6000), REPEAT (X'B2', 6000))"
hash_partitions="PARTITION BY HASH (id) PARTITIONS 2"
range_partitions="PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (10), PARTITION p1 VALUES LESS THAN MAXVALUE)"
list_partitions="PARTITION BY LIST (id) (PARTITION p0 VALUES IN (1, 2, 3), PARTITION p1 VALUES IN (11, 12, 13))"
# Each partitioned table has one row, id 1, which RANGE and LIST tables keep in p0 (CBRD-28614).
for spec in "t_reuse_part:$hash_partitions" "t_reuse_part_range:$range_partitions" \
	    "t_reuse_part_list:$list_partitions" "t_reuse_part_key:$range_partitions" \
	    "t_reuse_part_move:$list_partitions" "t_reuse_part_vacuum:$hash_partitions" \
	    "t_reuse_part_repl:$range_partitions" "t_reuse_part_move_vacuum:$list_partitions" \
	    "t_reuse_part_move_abort:$list_partitions"; do
  table=${spec%%:*}
  sql+="DROP TABLE IF EXISTS $table; CREATE TABLE $table ($columns) ${spec#*:}; INSERT INTO $table VALUES $row; "
done
sql+="DROP TABLE IF EXISTS t_reuse_repr; "
sql+="CREATE TABLE t_reuse_repr ($columns); "
sql+="INSERT INTO t_reuse_repr VALUES $row; "
sql+="ALTER TABLE t_reuse_repr ADD COLUMN extra INT DEFAULT 7;"

csql -S -u dba "$OOS_UNITTESTDB_NAME" -c "$sql"
