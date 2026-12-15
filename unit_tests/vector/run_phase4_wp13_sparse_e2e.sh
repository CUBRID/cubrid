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

DB_NAME="p4w13db"
PORT_ID="${VECTOR_TEST_PORT:-19546}"
WORK_DIR="$(mktemp -d /tmp/p4_wp13_XXXXXX)"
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

OUT1="$WORK_DIR/out1.txt"
csql -u dba "$DB_NAME" --no-auto-commit > "$OUT1" 2>&1 <<'SQL'
-- [1] SPARSEVEC(250002) + Dense VECTOR(4) Hybrid RAG table
CREATE TABLE hybrid_rag (
    id         INT PRIMARY KEY,
    title      VARCHAR(64),
    dept       VARCHAR(16),
    dense_emb  VECTOR(4),
    sparse_emb SPARSEVEC(250002)
);

INSERT INTO hybrid_rag VALUES
  (1, 'CUBRID MVCC Guide',     'DB',  VEC_FROM_TEXT('[1,0,0,0]'),       SPARSEVEC_FROM_TEXT('{10:2.5, 42:1.5, 250000:0.8}/250002')),
  (2, 'CUBRID Vector Manual',  'DB',  VEC_FROM_TEXT('[0.9,0.4,0,0]'),   SPARSEVEC_FROM_TEXT('{10:1.0, 99:3.0, 250000:1.2}/250002')),
  (3, 'eGovFrame 5.0 RAG',     'AI',  VEC_FROM_TEXT('[0.8,0.6,0,0]'),   SPARSEVEC_FROM_TEXT('{42:2.0, 99:2.0, 500:1.5}/250002')),
  (4, 'Legacy Backup Note',    'OPS', VEC_FROM_TEXT('[0,0,1,0]'),       SPARSEVEC_FROM_TEXT('{777:4.0}/250002')),
  (5, 'Empty Sparse Doc',      'OPS', VEC_FROM_TEXT('[0,0,0,1]'),       SPARSEVEC_FROM_TEXT('{}/250002'));
COMMIT;

-- [2] Verify SPARSEVEC_* functions + polymorphic distance functions
SELECT 'SPARSE_FUNCS',
       SPARSEVEC_DIM(sparse_emb) AS sdim,
       SPARSEVEC_NNZ(sparse_emb) AS snnz,
       SPARSEVEC_TO_TEXT(sparse_emb) AS stxt,
       ROUND(VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{10:2.0, 42:1.0}/250002')), 4) AS nip,
       ROUND(VEC_COSINE_DISTANCE(sparse_emb, SPARSEVEC_FROM_TEXT('{10:2.5, 42:1.5, 250000:0.8}/250002')), 4) AS cos_self
FROM hybrid_rag WHERE id = 1;

-- [3] Create Dense HNSW + Sparse SPARSE_INV indexes
CREATE VECTOR INDEX idx_hyb_dense  ON hybrid_rag (dense_emb)  WITH (TYPE='HNSW', DISTANCE='COSINE', QUANTIZATION='FP16');
CREATE VECTOR INDEX idx_hyb_sparse ON hybrid_rag (sparse_emb) WITH (TYPE='SPARSE_INV', DISTANCE='IP');
COMMIT;

SELECT 'SPARSE_STATS', VEC_INDEX_STATS('idx_hyb_sparse');

-- [4] Verify S_VECTOR_SCAN + SHOW TRACE on SPARSE_INV
SET TRACE ON OUTPUT TEXT;
SELECT 'SPARSE_TOP2', id, title, VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{10:2.0, 99:2.0}/250002')) AS d
FROM hybrid_rag
ORDER BY d ASC
LIMIT 2;
SHOW TRACE;
SET TRACE OFF;

-- [5] Single-SQL Dense + Sparse RRF Hybrid Search
SELECT 'HYBRID_RRF',
       h.id, h.title,
       ROUND(VEC_RRF_SCORE(d.r_d, s.r_s, 60), 6) AS rrf
FROM hybrid_rag h
LEFT JOIN (
    SELECT id, ROWNUM AS r_d FROM (
        SELECT id, VEC_COSINE_DISTANCE(dense_emb, VEC_FROM_TEXT('[0.95,0.3,0,0]')) AS dist
        FROM hybrid_rag ORDER BY dist ASC LIMIT 3
    ) t1
) d ON h.id = d.id
LEFT JOIN (
    SELECT id, ROWNUM AS r_s FROM (
        SELECT id, VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{10:2.0, 99:2.0}/250002')) AS dist
        FROM hybrid_rag ORDER BY dist ASC LIMIT 3
    ) t2
) s ON h.id = s.id
WHERE d.r_d IS NOT NULL OR s.r_s IS NOT NULL
ORDER BY rrf DESC, h.id ASC
LIMIT 3;

-- [6] MVCC RYOW + SAVEPOINT rollback on SPARSE_INV
SAVEPOINT sp_sparse;
INSERT INTO hybrid_rag VALUES (99, 'Uncommitted Hot Doc', 'DB', VEC_FROM_TEXT('[1,0,0,0]'), SPARSEVEC_FROM_TEXT('{10:100.0}/250002'));
SELECT 'SPARSE_RYOW', id, VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{10:1.0}/250002')) AS d
FROM hybrid_rag ORDER BY d ASC LIMIT 1;
ROLLBACK TO SAVEPOINT sp_sparse;
SELECT 'SPARSE_AFTER_RB', id, VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{10:1.0}/250002')) AS d
FROM hybrid_rag ORDER BY d ASC LIMIT 1;
COMMIT;
SQL

cat "$OUT1"
grep -q '"index_type":"SPARSE_INV"' "$OUT1"
grep -q '"live_nodes":5' "$OUT1"
grep -q 'SCAN (vector index: dba.hybrid_rag)' "$OUT1"
grep -q "'SPARSE_RYOW'.*99" "$OUT1"
grep -q "'SPARSE_AFTER_RB'.*1" "$OUT1"
grep -q "'HYBRID_RRF'" "$OUT1"

# [7] Cold Restart verification: restart cub_server and verify SPARSE_INV warms up & answers exact Top-1!
echo "=== Cold Restart Verification for SPARSE_INV ==="
cubrid server stop "$DB_NAME" >/dev/null
cubrid server start "$DB_NAME" >/dev/null

OUT2="$WORK_DIR/out2.txt"
csql -u dba "$DB_NAME" --no-auto-commit > "$OUT2" 2>&1 <<'SQL'
SELECT 'COLD_SPARSE_TOP1', id, VEC_NEG_INNER_PRODUCT(sparse_emb, SPARSEVEC_FROM_TEXT('{99:3.0, 10:1.0}/250002')) AS d
FROM hybrid_rag
ORDER BY d ASC
LIMIT 1;
SELECT 'COLD_SPARSE_STATS', VEC_INDEX_STATS('idx_hyb_sparse');
DROP TABLE hybrid_rag;
COMMIT;
SQL

cat "$OUT2"
grep -q "'COLD_SPARSE_TOP1'.*2" "$OUT2"
grep -q '"index_type":"SPARSE_INV"' "$OUT2"
grep -q '"live_nodes":5' "$OUT2"
echo "=== ALL PHASE 4 WP-13 SPARSEVEC + SPARSE_INV + RRF HYBRID TESTS PASSED ($CUBRID) ==="
