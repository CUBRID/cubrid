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

DB_NAME="p4w1112db"
PORT_ID="${VECTOR_TEST_PORT:-19544}"
WORK_DIR="$(mktemp -d /tmp/p4_wp11_12_XXXXXX)"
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
(cd "$CUBRID_DATABASES/$DB_NAME" && cubrid createdb --db-volume-size=32M --log-volume-size=32M "$DB_NAME" en_US.utf8 >/dev/null)
cubrid server start "$DB_NAME" >/dev/null

OUT="$WORK_DIR/out.txt"
csql -u dba "$DB_NAME" --no-auto-commit > "$OUT" 2>&1 <<'SQL'
-- [1] Global stats: check f16c_enabled & AVX2_FMA_F16C
SELECT 'GLOBAL_STATS', VEC_INDEX_STATS();

-- [2] Extended distance functions: L1, HAMMING, JACCARD
SELECT 'DIST_CHECK',
       ROUND(VEC_L1_DISTANCE(VEC_FROM_TEXT('[1,2,3,4]'), VEC_FROM_TEXT('[2,0,3,1]')), 4) AS l1,
       ROUND(VEC_HAMMING_DISTANCE(VEC_FROM_TEXT('[1,-1,0.5,0]'), VEC_FROM_TEXT('[1,2,0,-3]')), 4) AS ham,
       ROUND(VEC_JACCARD_DISTANCE(VEC_FROM_TEXT('[1,-1,0.5,0]'), VEC_FROM_TEXT('[1,2,0,-3]')), 4) AS jac;

-- [3] BQ1 + DIRECT_PAGE + L1/HAMMING/JACCARD HNSW indexes + S_VECTOR_SCAN SHOW TRACE
CREATE TABLE t_bq1 (id INT PRIMARY KEY, emb VECTOR(8));
INSERT INTO t_bq1 VALUES
  (1, VEC_FROM_TEXT('[1, 1, 1, 1, -1, -1, -1, -1]')),
  (2, VEC_FROM_TEXT('[1, 1, 1, -1, -1, -1, -1, -1]')),
  (3, VEC_FROM_TEXT('[-1, -1, -1, -1, 1, 1, 1, 1]')),
  (4, VEC_FROM_TEXT('[1, -1, 1, -1, 1, -1, 1, -1]'));
COMMIT;
CREATE VECTOR INDEX idx_bq1_cos ON t_bq1 (emb) WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='BQ1', STORAGE='DIRECT_PAGE');
CREATE VECTOR INDEX idx_l1 ON t_bq1 (emb) WITH (TYPE='HNSW', DISTANCE='L1', QUANTIZATION='FP16');
CREATE VECTOR INDEX idx_ham ON t_bq1 (emb) WITH (TYPE='HNSW', DISTANCE='HAMMING', QUANTIZATION='BQ1');
CREATE VECTOR INDEX idx_jac ON t_bq1 (emb) WITH (TYPE='HNSW', DISTANCE='JACCARD', QUANTIZATION='BQ1');
COMMIT;

SELECT 'BQ1_STATS', VEC_INDEX_STATS('idx_bq1_cos');
SELECT 'L1_STATS', VEC_INDEX_STATS('idx_l1');
SELECT 'HAM_STATS', VEC_INDEX_STATS('idx_ham');
SELECT 'JAC_STATS', VEC_INDEX_STATS('idx_jac');

SET TRACE ON OUTPUT TEXT;
SELECT 'BQ1_TOP1', id, VEC_COSINE_DISTANCE(emb, VEC_FROM_TEXT('[1,1,1,1,-1,-1,-1,-1]')) AS d FROM t_bq1 ORDER BY d ASC LIMIT 1;
SHOW TRACE;
SELECT 'L1_TOP1', id, VEC_L1_DISTANCE(emb, VEC_FROM_TEXT('[1,1,1,1,-1,-1,-1,-1]')) AS d FROM t_bq1 ORDER BY d ASC LIMIT 1;
SHOW TRACE;
SELECT 'HAM_TOP1', id, VEC_HAMMING_DISTANCE(emb, VEC_FROM_TEXT('[1,1,1,1,-1,-1,-1,-1]')) AS d FROM t_bq1 ORDER BY d ASC LIMIT 1;
SHOW TRACE;
SELECT 'JAC_TOP1', id, VEC_JACCARD_DISTANCE(emb, VEC_FROM_TEXT('[1,1,1,1,-1,-1,-1,-1]')) AS d FROM t_bq1 ORDER BY d ASC LIMIT 1;
SHOW TRACE;
SET TRACE OFF;

-- [4] Scalar math & utility functions (7 + VEC_RRF_SCORE)
SELECT 'MATH_ADD', VEC_TO_TEXT(VEC_ADD(VEC_FROM_TEXT('[1,2,3]'), VEC_FROM_TEXT('[4,5,6]')));
SELECT 'MATH_SUB', VEC_TO_TEXT(VEC_SUB(VEC_FROM_TEXT('[5,7,9]'), VEC_FROM_TEXT('[1,2,3]')));
SELECT 'MATH_MUL', VEC_TO_TEXT(VEC_MUL(VEC_FROM_TEXT('[2,3,4]'), VEC_FROM_TEXT('[5,6,7]')));
SELECT 'MATH_SCALE', VEC_TO_TEXT(VEC_SCALE(VEC_FROM_TEXT('[1,2,4]'), 2.5));
SELECT 'MATH_NORM', ROUND(VEC_NORM(VEC_NORMALIZE(VEC_FROM_TEXT('[3,4,0]'))), 5), VEC_TO_TEXT(VEC_NORMALIZE(VEC_FROM_TEXT('[3,4,0]')));
SELECT 'MATH_SUBVEC', VEC_TO_TEXT(VEC_SUBVECTOR(VEC_FROM_TEXT('[10,20,30,40,50]'), 2, 3));
SELECT 'MATH_CONCAT', VEC_DIM(VEC_CONCAT(VEC_FROM_TEXT('[1,2]'), VEC_FROM_TEXT('[3,4,5]'))), VEC_TO_TEXT(VEC_CONCAT(VEC_FROM_TEXT('[1,2]'), VEC_FROM_TEXT('[3,4,5]')));
SELECT 'MATH_RRF',
       ROUND(VEC_RRF_SCORE(1, 1), 6) AS rrf_both,
       ROUND(VEC_RRF_SCORE(1, NULL, 60), 6) AS rrf_one_null,
       ROUND(VEC_RRF_SCORE(NULL, NULL), 6) AS rrf_both_null;

-- [5] Native SQL Aggregates: VEC_SUM & VEC_AVG with GROUP BY & NULL skipping
CREATE TABLE t_agg (id INT PRIMARY KEY, grp VARCHAR(8), emb VECTOR(3));
INSERT INTO t_agg VALUES
  (1, 'G1', VEC_FROM_TEXT('[1, 2, 3]')),
  (2, 'G1', VEC_FROM_TEXT('[3, 4, 5]')),
  (3, 'G1', NULL),
  (4, 'G2', VEC_FROM_TEXT('[10, 20, 30]')),
  (5, 'G2', VEC_FROM_TEXT('[20, 40, 60]')),
  (6, 'G3', NULL);
COMMIT;

SELECT 'AGG_RES', grp, VEC_TO_TEXT(VEC_SUM(emb)) AS vsum, VEC_TO_TEXT(VEC_AVG(emb)) AS vavg
FROM t_agg
GROUP BY grp
ORDER BY grp;

-- [6] New system parameters dynamic check
SET SYSTEM PARAMETERS 'vector_build_threads=4';
SET SYSTEM PARAMETERS 'vector_concurrent_rebuild_batch=512';
SELECT 'PRM_OK', 1;

DROP TABLE t_bq1;
DROP TABLE t_agg;
COMMIT;
SQL

cat "$OUT"

# Assertions
grep -q '"f16c_enabled":true' "$OUT"
grep -q '"quantization":"BQ1"' "$OUT"
grep -q '"storage_backend":"DIRECT_PAGE"' "$OUT"
grep -q '"metric":"L1"' "$OUT"
grep -q '"metric":"HAMMING"' "$OUT"
grep -q '"metric":"JACCARD"' "$OUT"
test "$(grep -c 'SCAN (vector index: dba.t_bq1)' "$OUT")" -eq 4
grep -q "'\[5,7,9\]'" "$OUT"
grep -q "'\[4,5,6\]'" "$OUT"
grep -q "'\[10,18,28\]'" "$OUT"
grep -q "'\[2.5,5,10\]'" "$OUT"
grep -q "'\[20,30,40\]'" "$OUT"
grep -q "'\[1,2,3,4,5\]'" "$OUT"
grep -q "'\[4,6,8\]'" "$OUT"
grep -q "'\[2,3,4\]'" "$OUT"
grep -q "'\[30,60,90\]'" "$OUT"
grep -q "'\[15,30,45\]'" "$OUT"
grep -q "PRM_OK" "$OUT"

# Negative error test: VEC_SUBVECTOR out of range (-1435)
ERR_OUT="$WORK_DIR/err.txt"
set +e
csql -u dba "$DB_NAME" -c "SELECT VEC_SUBVECTOR(VEC_FROM_TEXT('[1,2,3]'), 2, 5);" > "$ERR_OUT" 2>&1
RC=$?
set -e
if [ "$RC" -eq 0 ]; then
  echo "FAIL: Expected VEC_SUBVECTOR out-of-range error" >&2
  exit 1
fi
grep -q "ERROR:" "$ERR_OUT"
echo "=== ALL PHASE 4 WP-11 + WP-12 LIVE E2E TESTS PASSED ($CUBRID) ==="
