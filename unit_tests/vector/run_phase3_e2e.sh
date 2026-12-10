#!/usr/bin/env bash
set -euo pipefail

# Strict isolation guard: NEVER touch /home/pdy/CUBRID!
export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "ABORT: refusing to use non-scratch CUBRID=$CUBRID" >&2
  exit 1
fi

export CUBRID_DATABASES="/tmp/cubrid_phase3_e2e_db"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"

SRC_ROOT="/home/pdy/github/cubrid-vector-dev"
JDBC_JAR="/home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar"
WORK_DIR="/tmp/phase3_e2e_work"
DB_NAME="p3vec"
MASTER_PORT=19633
BROKER_PORT=39610
SHM_ID=39611

cleanup() {
  (
    set +e
    cubrid broker stop >/dev/null 2>&1 || true
    cubrid server stop "$DB_NAME" >/dev/null 2>&1 || true
    cubrid master stop >/dev/null 2>&1 || true
    pkill -f "cub_pl $DB_NAME" >/dev/null 2>&1 || true
    rm -rf "$CUBRID_DATABASES" "$WORK_DIR" "$CUBRID/var/CUBRID_SOCK/"*
  )
}
trap cleanup EXIT
cleanup

mkdir -p "$CUBRID_DATABASES/$DB_NAME" "$WORK_DIR" "$CUBRID/var/CUBRID_SOCK" \
         "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log"

echo "=== [Part A] Compiling & Running Phase 3 C++ FP16 Unit + 3-Way Benchmark ==="
GXX="/usr/bin/g++"
"$GXX" -O3 -std=c++17 -DSA_MODE -pthread \
  -I"$SRC_ROOT/src/base" -I"$SRC_ROOT/src/compat" -I"$SRC_ROOT/src/storage/vector" \
  -I"$SRC_ROOT/src/storage" -I"$SRC_ROOT/src/thread" -I"$SRC_ROOT/src/heaplayers" \
  -I/home/pdy/github/build_cubrid_vector_release \
  -c "$SRC_ROOT/src/base/vector_simd_avx2.cpp" -mavx2 -mfma -o "$WORK_DIR/avx2.o"
"$GXX" -O3 -std=c++17 -DSA_MODE -pthread \
  -I"$SRC_ROOT/src/base" -I"$SRC_ROOT/src/compat" -I"$SRC_ROOT/src/storage/vector" \
  -I"$SRC_ROOT/src/storage" -I"$SRC_ROOT/src/thread" -I"$SRC_ROOT/src/heaplayers" \
  -I/home/pdy/github/build_cubrid_vector_release \
  -c "$SRC_ROOT/src/base/vector_simd_avx512.cpp" -mavx512f -mavx512vl -o "$WORK_DIR/avx512.o"
"$GXX" -O3 -std=c++17 -DSA_MODE -pthread \
  -I"$SRC_ROOT/src/base" -I"$SRC_ROOT/src/compat" -I"$SRC_ROOT/src/storage/vector" \
  -I"$SRC_ROOT/src/storage" -I"$SRC_ROOT/src/thread" -I"$SRC_ROOT/src/heaplayers" \
  -I/home/pdy/github/build_cubrid_vector_release \
  "$SRC_ROOT/unit_tests/vector/test_vector_fp16.cpp" \
  "$SRC_ROOT/src/base/vector_type.cpp" \
  "$SRC_ROOT/src/base/vector_simd.cpp" \
  "$SRC_ROOT/src/storage/vector/vector_pq.cpp" \
  "$SRC_ROOT/src/storage/vector/vector_graph_cache.cpp" \
  "$SRC_ROOT/src/storage/vector/hnsw_engine.cpp" \
  "$WORK_DIR/avx2.o" "$WORK_DIR/avx512.o" \
  -o "$WORK_DIR/test_vector_fp16"
"$WORK_DIR/test_vector_fp16"

echo ""
echo "=== [Part B] Live CUBRID 11.5 FP16 + ALTER VECTOR INDEX REBUILD/COMPACT E2E ==="
cat > "$CUBRID/conf/cubrid.conf" <<EOF
[common]
cubrid_port_id=$MASTER_PORT
data_buffer_size=128M
log_buffer_size=32M
sort_buffer_size=16M
max_clients=32
vector_cache_size=64M
EOF

cat > "$CUBRID/conf/cubrid_broker.conf" <<EOF
[broker]
MASTER_SHM_ID = $SHM_ID
ADMIN_LOG_FILE = log/broker/cubrid_broker.log

[%broker1]
SERVICE = ON
BROKER_PORT = $BROKER_PORT
MIN_NUM_APPL_SERVER = 2
MAX_NUM_APPL_SERVER = 8
APPL_SERVER_SHM_ID = $BROKER_PORT
LOG_DIR = log/broker/sql_log
ERROR_LOG_DIR = log/broker/error_log
SQL_LOG = OFF
TIME_TO_KILL = 120
SESSION_TIMEOUT = 300
KEEP_CONNECTION = AUTO
ACCESS_MODE = RW
EOF

(cd "$CUBRID_DATABASES/$DB_NAME" && cubrid createdb --db-volume-size=64M --log-volume-size=32M "$DB_NAME" en_US.utf8 >/dev/null)
cubrid server start "$DB_NAME" >/dev/null
cubrid broker start >/dev/null
sleep 1

javac -encoding UTF-8 -cp "$JDBC_JAR" -d "$WORK_DIR" "$SRC_ROOT/unit_tests/vector/Phase3Fp16AndRebuildTest.java"
java -cp "$WORK_DIR:$JDBC_JAR" Phase3Fp16AndRebuildTest "jdbc:cubrid:localhost:${BROKER_PORT}:${DB_NAME}:::?charset=utf-8"
