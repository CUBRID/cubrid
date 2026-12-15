#!/usr/bin/env bash
set -euo pipefail

export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "SAFETY ABORT: CUBRID must point to scratch install_cubrid_vector_*, got: $CUBRID" >&2
  exit 1
fi
export CUBRID_DATABASES="$CUBRID/databases"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"

DB_NAME="p4w15db"
PORT_ID="${VECTOR_TEST_PORT:-19548}"
WORK_DIR="$(mktemp -d /tmp/p4_wp15_XXXXXX)"
CONF_BAK="$WORK_DIR/cubrid.conf.bak"
cp "$CUBRID/conf/cubrid.conf" "$CONF_BAK"

cleanup() {
  (
    set +e
    cubrid server stop "$DB_NAME" >/dev/null 2>&1
    cubrid service stop >/dev/null 2>&1
    cp "$CONF_BAK" "$CUBRID/conf/cubrid.conf" >/dev/null 2>&1
    rm -rf "$CUBRID_DATABASES/$DB_NAME" "$WORK_DIR"
    sed -i "/^${DB_NAME}[[:space:]]/d" "$CUBRID_DATABASES/databases.txt" >/dev/null 2>&1
  )
}
trap cleanup EXIT

cubrid service stop >/dev/null 2>&1 || true
rm -rf "$CUBRID_DATABASES/$DB_NAME"
mkdir -p "$CUBRID_DATABASES/$DB_NAME"
sed -i "/^${DB_NAME}[[:space:]]/d" "$CUBRID_DATABASES/databases.txt" 2>/dev/null || true

cat > "$CUBRID/conf/cubrid.conf" <<EOF
[common]
cubrid_port_id=${PORT_ID}
data_buffer_size=128M
log_buffer_size=16M
vector_cache_size=64M
vector_hnsw_ef_search=64
EOF

echo "=== Creating & starting DB ($DB_NAME) on $CUBRID ==="
"$CUBRID/bin/cubrid" createdb --db-volume-size=32M --log-volume-size=32M -F "$CUBRID_DATABASES/$DB_NAME" "$DB_NAME" en_US.utf8 >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1 || true
-- ============================================================
-- 1. RANGE Partitioned Table + Local Vector Indexes
-- ============================================================
CREATE TABLE events_range (
  id INT,
  yr INT,
  emb VECTOR(4)
) PARTITION BY RANGE (yr) (
  PARTITION p2024 VALUES LESS THAN (2025),
  PARTITION p2025 VALUES LESS THAN (2026),
  PARTITION p2026 VALUES LESS THAN (2027)
);

INSERT INTO events_range VALUES
  (1, 2024, VEC_FROM_TEXT('[1.0, 0.0, 0.0, 0.0]')),
  (2, 2024, VEC_FROM_TEXT('[0.0, 1.0, 0.0, 0.0]')),
  (3, 2025, VEC_FROM_TEXT('[0.95, 0.05, 0.0, 0.0]')),
  (4, 2025, VEC_FROM_TEXT('[0.0, 0.0, 1.0, 0.0]')),
  (5, 2026, VEC_FROM_TEXT('[0.99, 0.01, 0.0, 0.0]')),
  (6, 2026, VEC_FROM_TEXT('[0.0, 0.0, 0.0, 1.0]'));
COMMIT;

CREATE VECTOR INDEX idx_ev_range ON events_range (emb)
  WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='INT8');
COMMIT;

SELECT 'RANGE_STATS_INIT', VEC_INDEX_STATS('idx_ev_range');

-- 1a. Single-partition pruning (yr = 2026) -> ONLY p2026 scanned via S_VECTOR_SCAN
SET TRACE ON;
SELECT 'RANGE_1P', id, yr FROM events_range
WHERE yr = 2026
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;

-- 1b. Multi-partition pruning (yr IN (2025, 2026)) -> p2025 + p2026 scanned via S_VECTOR_SCAN
SELECT 'RANGE_2P', id, yr FROM events_range
WHERE yr IN (2025, 2026)
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;

-- 1c. Cross-partition full Top-3 -> global Top-3 (id 1, 5, 3)
SELECT 'RANGE_ALL', id, yr FROM events_range
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 3;
SHOW TRACE;
SET TRACE OFF;

-- 1d. Per-partition REBUILD
ALTER VECTOR INDEX idx_ev_range ON events_range PARTITION (p2026) REBUILD;
COMMIT;

-- 1e. ADD PARTITION
ALTER TABLE events_range ADD PARTITION (PARTITION p2027 VALUES LESS THAN (2028));
INSERT INTO events_range VALUES (7, 2027, VEC_FROM_TEXT('[1.0, 0.0, 0.0, 0.0]'));
COMMIT;
SELECT 'RANGE_AFTER_ADD', VEC_INDEX_STATS('idx_ev_range');
SELECT 'RANGE_P2027', id, yr FROM events_range
WHERE yr = 2027
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;

-- 1f. DROP PARTITION (instant O(1), 0 tombstones)
ALTER TABLE events_range DROP PARTITION p2024;
COMMIT;
SELECT 'RANGE_AFTER_DROP', VEC_INDEX_STATS('idx_ev_range');

-- 1g. REORGANIZE PARTITION
ALTER TABLE events_range REORGANIZE PARTITION p2025 INTO (
  PARTITION p2025a VALUES LESS THAN (2025),
  PARTITION p2025b VALUES LESS THAN (2026)
);
COMMIT;
SELECT 'RANGE_AFTER_REORG', VEC_INDEX_STATS('idx_ev_range');
SELECT 'RANGE_REORG_Q', id, yr FROM events_range
WHERE yr = 2025
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;

-- 1h. PROMOTE PARTITION
ALTER TABLE events_range PROMOTE PARTITION p2027;
COMMIT;
SELECT 'RANGE_AFTER_PROMOTE', VEC_INDEX_STATS('idx_ev_range');
SET TRACE ON;
SELECT 'PROMOTED_STANDALONE', id, yr FROM events_range__p__p2027
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;
SHOW TRACE;
SET TRACE OFF;

-- 1i. REMOVE PARTITIONING
ALTER TABLE events_range REMOVE PARTITIONING;
COMMIT;
SELECT 'RANGE_AFTER_REMOVE', VEC_INDEX_STATS('idx_ev_range');
SELECT 'REMOVED_Q', id, yr FROM events_range
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;

-- ============================================================
-- 2. LIST Partitioned Table + TRUNCATE
-- ============================================================
CREATE TABLE events_list (
  id INT,
  region VARCHAR(16),
  emb VECTOR(4)
) PARTITION BY LIST (region) (
  PARTITION p_kr VALUES IN ('KR'),
  PARTITION p_us VALUES IN ('US'),
  PARTITION p_jp VALUES IN ('JP')
);

INSERT INTO events_list VALUES
  (10, 'KR', VEC_FROM_TEXT('[1,0,0,0]')),
  (20, 'US', VEC_FROM_TEXT('[0.9,0.1,0,0]')),
  (30, 'JP', VEC_FROM_TEXT('[0.8,0.2,0,0]'));
CREATE VECTOR INDEX idx_ev_list ON events_list (emb)
  WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='FP16');
COMMIT;

SELECT 'LIST_KR', id, region FROM events_list
WHERE region = 'KR'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;

TRUNCATE TABLE events_list;
COMMIT;
SELECT 'LIST_AFTER_TRUNC', VEC_INDEX_STATS('idx_ev_list');

-- ============================================================
-- 3. HASH Partitioned Table + COALESCE PARTITION (kept for Cold Restart!)
-- ============================================================
CREATE TABLE events_hash (
  id INT,
  k INT,
  emb VECTOR(4)
) PARTITION BY HASH (k) PARTITIONS 4;

INSERT INTO events_hash VALUES
  (101, 1, VEC_FROM_TEXT('[1.0, 0.0, 0.0, 0.0]')),
  (102, 2, VEC_FROM_TEXT('[0.9, 0.1, 0.0, 0.0]')),
  (103, 3, VEC_FROM_TEXT('[0.0, 1.0, 0.0, 0.0]')),
  (104, 4, VEC_FROM_TEXT('[0.0, 0.0, 1.0, 0.0]'));
CREATE VECTOR INDEX idx_ev_hash ON events_hash (emb)
  WITH (TYPE='HNSW', DISTANCE='L2', QUANTIZATION='FP32');
COMMIT;

SELECT 'HASH_INIT', VEC_INDEX_STATS('idx_ev_hash');

ALTER TABLE events_hash COALESCE PARTITION 2;
COMMIT;
SELECT 'HASH_AFTER_COALESCE', VEC_INDEX_STATS('idx_ev_hash');
SELECT 'HASH_Q', id, k FROM events_hash
ORDER BY VEC_L2_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
COMMIT;
SQL
)

echo "$OUT"

# Assertions
echo "$OUT" | grep -F 'RANGE_STATS_INIT' | grep -q '"is_partition_parent":true'
echo "$OUT" | grep -F 'RANGE_STATS_INIT' | grep -q '"partition_count":3'
echo "$OUT" | grep -F 'RANGE_STATS_INIT' | grep -q '"live_nodes":6'

echo "$OUT" | grep -F 'RANGE_1P' | grep -qE '5[[:space:]]+2026'
echo "$OUT" | grep -F 'RANGE_2P' | grep -qE '5[[:space:]]+2026'
echo "$OUT" | grep -F 'RANGE_2P' | grep -qE '3[[:space:]]+2025'
echo "$OUT" | grep -F 'RANGE_ALL' | grep -qE '1[[:space:]]+2024'

echo "$OUT" | grep -F 'RANGE_AFTER_ADD' | grep -q '"partition_count":4'
echo "$OUT" | grep -F 'RANGE_AFTER_ADD' | grep -q '"live_nodes":7'
echo "$OUT" | grep -F 'RANGE_P2027' | grep -qE '7[[:space:]]+2027'

echo "$OUT" | grep -F 'RANGE_AFTER_DROP' | grep -q '"partition_count":3'
echo "$OUT" | grep -F 'RANGE_AFTER_DROP' | grep -q '"live_nodes":5'

echo "$OUT" | grep -F 'RANGE_AFTER_REORG' | grep -q '"partition_count":4'
echo "$OUT" | grep -F 'RANGE_REORG_Q' | grep -qE '3[[:space:]]+2025'

echo "$OUT" | grep -F 'RANGE_AFTER_PROMOTE' | grep -q '"partition_count":3'
echo "$OUT" | grep -F 'PROMOTED_STANDALONE' | grep -qE '7[[:space:]]+2027'

echo "$OUT" | grep -F 'RANGE_AFTER_REMOVE' | grep -q '"live_nodes":4'
echo "$OUT" | grep -F 'REMOVED_Q' | grep -qE '5[[:space:]]+2026'

echo "$OUT" | grep -F 'LIST_KR' | grep -qE '10[[:space:]]+.*KR'
echo "$OUT" | grep -F 'LIST_AFTER_TRUNC' | grep -q '"live_nodes":0'

echo "$OUT" | grep -F 'HASH_INIT' | grep -q '"partition_count":4'
echo "$OUT" | grep -F 'HASH_AFTER_COALESCE' | grep -q '"partition_count":2'
echo "$OUT" | grep -F 'HASH_AFTER_COALESCE' | grep -q '"live_nodes":4'
echo "$OUT" | grep -F 'HASH_Q' | grep -qE '101[[:space:]]+1'

VEC_TRACES=$(echo "$OUT" | grep -c 'SCAN (vector index:' || true)
if [ "$VEC_TRACES" -lt 4 ]; then
  echo "FAIL: Expected >= 4 vector index traces (RANGE_1P, RANGE_2P, RANGE_ALL, PROMOTED_STANDALONE), got $VEC_TRACES"
  exit 1
fi

# Cold Restart Verification on Partitioned Hash Index
echo "=== Cold Restart Verification for Partitioned Vector Indexes ==="
"$CUBRID/bin/cubrid" server stop "$DB_NAME" >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

COLD_OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1 || true
SELECT 'COLD_HASH_STATS', VEC_INDEX_STATS('idx_ev_hash');
SET TRACE ON;
SELECT 'COLD_HASH_TOP2', id, k FROM events_hash
ORDER BY VEC_L2_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;
SET TRACE OFF;
DROP VECTOR INDEX idx_ev_hash ON events_hash;
DROP VECTOR INDEX idx_ev_list ON events_list;
DROP VECTOR INDEX idx_ev_range ON events_range;
COMMIT;
SQL
)

echo "$COLD_OUT"
echo "$COLD_OUT" | grep -F 'COLD_HASH_STATS' | grep -q '"is_partition_parent":true'
echo "$COLD_OUT" | grep -F 'COLD_HASH_STATS' | grep -q '"partition_count":2'
echo "$COLD_OUT" | grep -F 'COLD_HASH_STATS' | grep -q '"live_nodes":4'
echo "$COLD_OUT" | grep -F 'COLD_HASH_TOP2' | grep -qE '101[[:space:]]+1'
echo "$COLD_OUT" | grep -q 'SCAN (vector index:'

echo "=== ALL PHASE 4 WP-15 PARTITIONED VECTOR INDEX TESTS PASSED ($CUBRID) ==="
