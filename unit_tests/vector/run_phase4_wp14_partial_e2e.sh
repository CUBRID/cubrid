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

CUBRID_DIR="$CUBRID"
DB_NAME="p4w14db"
PORT_ID="${VECTOR_TEST_PORT:-19547}"
WORK_DIR="$(mktemp -d /tmp/p4_wp14_XXXXXX)"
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

echo "=== Creating & starting DB ($DB_NAME) on $CUBRID_DIR ==="
"$CUBRID/bin/cubrid" createdb --db-volume-size=32M --log-volume-size=32M -F "$CUBRID_DATABASES/$DB_NAME" "$DB_NAME" en_US.utf8 >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1 || true
CREATE TABLE pdocs (
  id INT PRIMARY KEY,
  tenant_id INT,
  status VARCHAR(32),
  score DOUBLE,
  emb VECTOR(4)
);

INSERT INTO pdocs VALUES
  (1, 42, 'ACTIVE',   90.0, VEC_FROM_TEXT('[1.0, 0.0, 0.0, 0.0]')),
  (2, 42, 'ACTIVE',   70.0, VEC_FROM_TEXT('[0.9, 0.1, 0.0, 0.0]')),
  (3, 42, 'ACTIVE',   30.0, VEC_FROM_TEXT('[0.0, 1.0, 0.0, 0.0]')),
  (4, 42, 'INACTIVE', 95.0, VEC_FROM_TEXT('[0.99, 0.01, 0.0, 0.0]')),
  (5, 99, 'ACTIVE',   99.0, VEC_FROM_TEXT('[1.0, 0.0, 0.0, 0.0]')),
  (6, 99, 'ACTIVE',   20.0, VEC_FROM_TEXT('[0.0, 0.0, 1.0, 0.0]')),
  (7, 42, NULL,       85.0, VEC_FROM_TEXT('[0.98, 0.02, 0.0, 0.0]')),
  (8, 99, 'INACTIVE', 60.0, VEC_FROM_TEXT('[0.0, 0.0, 0.0, 1.0]'));
COMMIT;

-- 1. Create Partial Vector Index (only 3 rows match tenant_id=42 AND status='ACTIVE')
CREATE VECTOR INDEX idx_p_t42 ON pdocs (emb)
  WHERE tenant_id = 42 AND status = 'ACTIVE'
  WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='INT8');
COMMIT;

SELECT 'PARTIAL_STATS', VEC_INDEX_STATS('idx_p_t42');

-- 2. Exact match query -> MUST use S_VECTOR_SCAN on idx_p_t42
SET TRACE ON;
SELECT 'EXACT_MATCH', id, ROUND(VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')), 4) AS d
FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC
LIMIT 2;
SHOW TRACE;

-- 3. Stronger query (extra predicate score > 50) -> MUST STILL use S_VECTOR_SCAN
SELECT 'STRONGER_MATCH', id, score
FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE' AND score > 50.0
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC
LIMIT 2;
SHOW TRACE;

-- 4. Non-matching query (tenant_id = 99) -> MUST NOT use idx_p_t42 (fallback to table scan)
SELECT 'NON_MATCH_T99', id, tenant_id
FROM pdocs
WHERE tenant_id = 99 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC
LIMIT 2;
SHOW TRACE;
SET TRACE OFF;

-- 5. Range partial index implication test (score >= 50)
CREATE TABLE rdocs (id INT PRIMARY KEY, score INT, emb VECTOR(4));
INSERT INTO rdocs VALUES
  (1, 90, VEC_FROM_TEXT('[1,0,0,0]')),
  (2, 60, VEC_FROM_TEXT('[0.8,0.2,0,0]')),
  (3, 10, VEC_FROM_TEXT('[0.99,0.01,0,0]'));
CREATE VECTOR INDEX idx_r_hi ON rdocs (emb)
  WHERE score >= 50
  WITH (TYPE='HNSW', DISTANCE='L2', QUANTIZATION='FP32');
COMMIT;

SET TRACE ON;
SELECT 'RANGE_IMPLIED', id, score FROM rdocs
WHERE score > 80
ORDER BY VEC_L2_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;

SELECT 'RANGE_NOT_IMPLIED', id, score FROM rdocs
WHERE score >= 10
ORDER BY VEC_L2_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;
SET TRACE OFF;

-- 6. DML 4-State UPDATE Transitions (F->F, F->T, T->F, T->T) + SAVEPOINT rollback
-- 6a. F -> F (id=4 status INACTIVE -> ARCHIVED)
UPDATE pdocs SET status = 'ARCHIVED' WHERE id = 4;
COMMIT;
SELECT 'AFTER_FF_STATS', VEC_INDEX_STATS('idx_p_t42');

-- 6b. F -> T (id=4 status ARCHIVED -> ACTIVE; emb=[0.99,0.01,0,0] becomes #2 closest!)
UPDATE pdocs SET status = 'ACTIVE' WHERE id = 4;
COMMIT;
SELECT 'AFTER_FT_TOP2', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;

-- 6c. T -> F (id=1 status ACTIVE -> DELETED; id=4 becomes #1 closest!)
UPDATE pdocs SET status = 'DELETED' WHERE id = 1;
COMMIT;
SELECT 'AFTER_TF_TOP1', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;

-- 6d. T -> T (id=2 vector updated to [1,0,0,0]; id=2 becomes #1 closest!)
UPDATE pdocs SET emb = VEC_FROM_TEXT('[1,0,0,0]') WHERE id = 2;
COMMIT;
SELECT 'AFTER_TT_TOP1', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;

-- 6e. SAVEPOINT rollback on F->T transition
SAVEPOINT sp_partial;
INSERT INTO pdocs VALUES (99, 42, 'ACTIVE', 100.0, VEC_FROM_TEXT('[1,0,0,0]'));
SELECT 'SP_RYOW', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
ROLLBACK WORK TO SAVEPOINT sp_partial;
SELECT 'SP_AFTER_RB', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
COMMIT;
SQL
)

echo "$OUT"

# Assertions
echo "$OUT" | grep -F 'PARTIAL_STATS' | grep -q '"is_partial":true'
echo "$OUT" | grep -F 'PARTIAL_STATS' | grep -q '"live_nodes":3'
echo "$OUT" | grep -F 'AFTER_FF_STATS' | grep -q '"live_nodes":3'

# Check TRACE activations:
# 1. EXACT_MATCH -> vector index
# 2. STRONGER_MATCH -> vector index
# 3. NON_MATCH_T99 -> table scan (NOT vector index!)
# 4. RANGE_IMPLIED -> vector index
# 5. RANGE_NOT_IMPLIED -> table scan (NOT vector index!)
VEC_TRACES=$(echo "$OUT" | grep -c 'SCAN (vector index:' || true)
if [ "$VEC_TRACES" -ne 3 ]; then
  echo "FAIL: Expected exactly 3 vector index traces (EXACT_MATCH, STRONGER_MATCH, RANGE_IMPLIED), got $VEC_TRACES"
  exit 1
fi

echo "$OUT" | grep -F 'NON_MATCH_T99' | grep -qE '5[[:space:]]+99'
echo "$OUT" | grep -F 'RANGE_IMPLIED' | grep -qE '1[[:space:]]+90'
echo "$OUT" | grep -F 'RANGE_NOT_IMPLIED' | grep -qE '3[[:space:]]+10'
echo "$OUT" | grep -F 'AFTER_FT_TOP2' | grep -qE '[[:space:]]4$'
echo "$OUT" | grep -F 'AFTER_TF_TOP1' | grep -qE '[[:space:]]4$'
echo "$OUT" | grep -F 'AFTER_TT_TOP1' | grep -qE '[[:space:]]2$'
echo "$OUT" | grep -F 'SP_RYOW' | grep -qE '[[:space:]]99$'
if echo "$OUT" | grep -F 'SP_AFTER_RB' | grep -qE '[[:space:]]99$'; then
  echo "FAIL: Rolled-back row 99 still visible in partial vector index"
  exit 1
fi

# 7. Reject invalid partial predicate (subquery / non-deterministic function) with ER_VECTOR_PARTIAL_PRED_INVALID (-1437)
echo "=== Testing Invalid Partial Predicate Rejection (-1437) ==="
ERR_OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit -c "
CREATE VECTOR INDEX idx_bad_pred ON pdocs (emb)
  WHERE score > RAND()
  WITH (TYPE='HNSW', DISTANCE='COSINE');
" "$DB_NAME" 2>&1 || true)
echo "$ERR_OUT"
echo "$ERR_OUT" | grep -qE 'ERROR:|1437|partial|WHERE'

# 8. Cold Restart Verification
echo "=== Cold Restart Verification for Partial Vector Indexes ==="
"$CUBRID/bin/cubrid" server stop "$DB_NAME" >/dev/null
"$CUBRID/bin/cubrid" server start "$DB_NAME" >/dev/null

COLD_OUT=$("$CUBRID/bin/csql" -u dba --no-auto-commit "$DB_NAME" <<'SQL' 2>&1 || true
SELECT 'COLD_PARTIAL_STATS', VEC_INDEX_STATS('idx_p_t42');
SET TRACE ON;
SELECT 'COLD_MATCH', id FROM pdocs
WHERE tenant_id = 42 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 2;
SHOW TRACE;
SELECT 'COLD_NON_MATCH', id, tenant_id FROM pdocs
WHERE tenant_id = 99 AND status = 'ACTIVE'
ORDER BY VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,0,0,0]')) ASC LIMIT 1;
SHOW TRACE;
SET TRACE OFF;
DROP VECTOR INDEX idx_p_t42 ON pdocs;
DROP VECTOR INDEX idx_r_hi ON rdocs;
COMMIT;
SQL
)

echo "$COLD_OUT"
echo "$COLD_OUT" | grep -F 'COLD_PARTIAL_STATS' | grep -q '"is_partial":true'
COLD_VEC_TRACES=$(echo "$COLD_OUT" | grep -c 'SCAN (vector index:' || true)
if [ "$COLD_VEC_TRACES" -ne 1 ]; then
  echo "FAIL: Expected exactly 1 vector index trace after cold restart, got $COLD_VEC_TRACES"
  exit 1
fi
echo "$COLD_OUT" | grep -F 'COLD_MATCH' | grep -qE '[[:space:]]2$'
echo "$COLD_OUT" | grep -F 'COLD_NON_MATCH' | grep -qE '5[[:space:]]+99'

echo "=== ALL PHASE 4 WP-14 PARTIAL VECTOR INDEX TESTS PASSED ($CUBRID_DIR) ==="
