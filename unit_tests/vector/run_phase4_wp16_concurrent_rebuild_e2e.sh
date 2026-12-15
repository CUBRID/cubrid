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

DB_NAME="p4w16db"
PORT_ID="${VECTOR_TEST_PORT:-19550}"
WORK_DIR="$(mktemp -d /tmp/p4_wp16_XXXXXX)"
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
vector_build_threads=4
vector_build_memory_limit=32M
vector_concurrent_rebuild_batch=256
EOF

echo "=== Creating & starting DB ($DB_NAME) on $CUBRID ==="
"$CUBRID/bin/cubrid" createdb --db-volume-size=64M --log-volume-size=32M -F "$CUBRID_DATABASES/$DB_NAME" "$DB_NAME" en_US.utf8 >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

# Generate 1,200 16D rows via Python for fast, deterministic parallel streaming build
python3 - <<'PY' > "$WORK_DIR/load.sql"
import math
print("CREATE TABLE cdocs (id INT PRIMARY KEY, grp INT, emb VECTOR(16));")
for i in range(1, 1201):
    ang = (i % 360) * math.pi / 180.0
    v = [round(math.cos(ang + k * 0.1), 4) for k in range(16)]
    if i == 1:
        v = [1.0] + [0.0]*15
    v_str = "[" + ",".join(str(x) for x in v) + "]"
    print(f"INSERT INTO cdocs VALUES ({i}, {i % 10}, VEC_FROM_TEXT('{v_str}'));")
print("COMMIT;")
PY

echo "=== Loading 1,200 x 16D rows & building with WITH (PARALLEL=4) ==="
"$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" -i "$WORK_DIR/load.sql" >/dev/null

OUT1=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1
CREATE VECTOR INDEX idx_cdocs_emb ON cdocs (emb)
  WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='INT8', PARALLEL=4);
COMMIT;
SELECT 'INIT_STATS', VEC_INDEX_STATS('idx_cdocs_emb');

-- Create 200 tombstones
DELETE FROM cdocs WHERE id BETWEEN 1001 AND 1200;
COMMIT;
SELECT 'BEFORE_REBUILD_STATS', VEC_INDEX_STATS('idx_cdocs_emb');

-- Online non-blocking REBUILD CONCURRENTLY
ALTER VECTOR INDEX idx_cdocs_emb ON cdocs REBUILD CONCURRENTLY;
COMMIT;
SELECT 'AFTER_REBUILD_STATS', VEC_INDEX_STATS('idx_cdocs_emb');
SELECT 'CATALOG_TABLES', meta_table, graph_table FROM _cub_vector_indexes WHERE index_name = 'idx_cdocs_emb';

SET TRACE ON;
SELECT 'POST_REBUILD_TOP1', id FROM cdocs
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]')) ASC LIMIT 1;
SHOW TRACE;
SET TRACE OFF;
COMMIT;
SQL
)
echo "$OUT1"

echo "$OUT1" | grep -F 'INIT_STATS' | grep -q '"parallel_threads":4'
echo "$OUT1" | grep -F 'INIT_STATS' | grep -q '"live_nodes":1200'
echo "$OUT1" | grep -F 'BEFORE_REBUILD_STATS' | grep -q '"tombstone_nodes":200'
echo "$OUT1" | grep -F 'AFTER_REBUILD_STATS' | grep -q '"live_nodes":1000'
echo "$OUT1" | grep -F 'AFTER_REBUILD_STATS' | grep -q '"tombstone_nodes":0'
echo "$OUT1" | grep -F 'AFTER_REBUILD_STATS' | grep -q '"rebuild_in_progress":false'
echo "$OUT1" | grep -F 'AFTER_REBUILD_STATS' | grep -q '"rebuild_phase":"IDLE"'
echo "$OUT1" | grep -F 'CATALOG_TABLES' | grep -q '__cub_vec_sh_'
echo "$OUT1" | grep -F 'POST_REBUILD_TOP1' | grep -qE '[[:space:]]1$'
echo "$OUT1" | grep -q 'SCAN (vector index: dba.cdocs)'

# Concurrent Stress Test: 4 Writers + 4 Readers running concurrently with REBUILD CONCURRENTLY
echo "=== Concurrent 4-Writer + 4-Reader Stress During REBUILD CONCURRENTLY ==="
PIDS=()
for w in 1 2 3 4; do
  (
    set +e
    BASE=$((2000 + w * 100))
    for k in $(seq 1 15); do
      ID=$((BASE + k))
      ERR_OUT=$("$CUBRID/bin/csql" -u dba -c "INSERT INTO cdocs VALUES ($ID, $w, VEC_FROM_TEXT('[0.99,0.01,0,0,0,0,0,0,0,0,0,0,0,0,0,0]'));" "$DB_NAME" 2>&1)
      RC=$?
      if [ "$RC" -ne 0 ] || echo "$ERR_OUT" | grep -q "ERROR:"; then
        echo "WRITER $w (id=$ID, rc=$RC) FAILED: $ERR_OUT" >&2
        exit 1
      fi
    done
  ) &
  PIDS+=($!)
done

for r in 1 2 3 4; do
  (
    set +e
    for k in $(seq 1 15); do
      ERR_OUT=$("$CUBRID/bin/csql" -u dba -c "SELECT id FROM cdocs ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]')) ASC LIMIT 5;" "$DB_NAME" 2>&1)
      RC=$?
      if [ "$RC" -ne 0 ] || echo "$ERR_OUT" | grep -q "ERROR:"; then
        echo "READER $r (iter=$k, rc=$RC) FAILED: $ERR_OUT" >&2
        exit 1
      fi
    done
  ) &
  PIDS+=($!)
done

# Run REBUILD CONCURRENTLY right in the middle of active writes & reads!
REBUILD2_OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1
ALTER VECTOR INDEX idx_cdocs_emb ON cdocs REBUILD CONCURRENTLY;
COMMIT;
SQL
)
echo "$REBUILD2_OUT"
if echo "$REBUILD2_OUT" | grep -q 'ERROR:'; then
  echo "FAIL: second REBUILD CONCURRENTLY returned an error!"
  exit 1
fi

FAIL_CNT=0
for pid in "${PIDS[@]}"; do
  if ! wait "$pid"; then
    FAIL_CNT=$((FAIL_CNT + 1))
  fi
done
if [ "$FAIL_CNT" -ne 0 ]; then
  echo "FAIL: $FAIL_CNT concurrent worker(s) failed during REBUILD CONCURRENTLY"
  exit 1
fi

OUT2=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1
SELECT 'FINAL_COUNT', COUNT(*) FROM cdocs;
SELECT 'FINAL_STATS', VEC_INDEX_STATS('idx_cdocs_emb');
-- Insert a unique needle row and verify immediate visibility via S_VECTOR_SCAN
INSERT INTO cdocs VALUES (9999, 9, VEC_FROM_TEXT('[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1]'));
COMMIT;
SELECT 'NEEDLE_TOP1', id FROM cdocs
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1]')) ASC LIMIT 1;
COMMIT;
SQL
)
echo "$OUT2"
echo "$OUT2" | grep -F 'FINAL_COUNT' | grep -q '1060'
echo "$OUT2" | grep -F 'FINAL_STATS' | grep -q '"live_nodes":1060'
echo "$OUT2" | grep -F 'NEEDLE_TOP1' | grep -qE '[[:space:]]9999$'

# Cold Restart Verification after REBUILD CONCURRENTLY
echo "=== Cold Restart Verification after REBUILD CONCURRENTLY ==="
"$CUBRID/bin/cubrid" server stop "$DB_NAME" >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

COLD_OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1
SELECT 'COLD_STATS', VEC_INDEX_STATS('idx_cdocs_emb');
SET TRACE ON;
SELECT 'COLD_NEEDLE', id FROM cdocs
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1]')) ASC LIMIT 1;
SHOW TRACE;
SET TRACE OFF;
DROP VECTOR INDEX idx_cdocs_emb ON cdocs;
COMMIT;
SQL
)
echo "$COLD_OUT"
echo "$COLD_OUT" | grep -F 'COLD_STATS' | grep -q '"live_nodes":1061'
echo "$COLD_OUT" | grep -F 'COLD_NEEDLE' | grep -qE '[[:space:]]9999$'
echo "$COLD_OUT" | grep -q 'SCAN (vector index: dba.cdocs)'

echo "=== ALL PHASE 4 WP-16 STREAMING PARALLEL BUILD & REBUILD CONCURRENTLY TESTS PASSED ($CUBRID) ==="
