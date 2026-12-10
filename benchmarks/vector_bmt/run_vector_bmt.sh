#!/usr/bin/env bash
set -euo pipefail

export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "SAFETY ABORT: CUBRID must point to a scratch install_cubrid_vector_* directory, got: $CUBRID" >&2
  exit 1
fi
export CUBRID_DATABASES="$CUBRID/databases"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"
JDBC_JAR="${JDBC_JAR:-/home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

mkdir -p /tmp/vector_bmt_build /tmp/vector_bmt_classes "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log"

INC_FLAGS="-I$REPO_ROOT/src/base -I$REPO_ROOT/src/storage/vector -I$REPO_ROOT/src/compat -I$REPO_ROOT/src/storage -I/home/pdy/github/build_cubrid_vector_release"
g++ -std=c++17 -O3 -mavx2 -mfma -mf16c $INC_FLAGS -c "$REPO_ROOT/src/base/vector_simd_avx2.cpp" -o /tmp/vector_bmt_build/avx2.o
g++ -std=c++17 -O3 -mavx512f -mavx512vl $INC_FLAGS -c "$REPO_ROOT/src/base/vector_simd_avx512.cpp" -o /tmp/vector_bmt_build/avx512.o
g++ -std=c++17 -O3 -pthread -DSA_MODE $INC_FLAGS \
  "$SCRIPT_DIR/bmt_hnsw_core.cpp" \
  "$REPO_ROOT/src/base/vector_type.cpp" \
  "$REPO_ROOT/src/base/vector_simd.cpp" \
  "$REPO_ROOT/src/storage/vector/vector_pq.cpp" \
  "$REPO_ROOT/src/storage/vector/vector_graph_cache.cpp" \
  "$REPO_ROOT/src/storage/vector/hnsw_engine.cpp" \
  /tmp/vector_bmt_build/avx2.o /tmp/vector_bmt_build/avx512.o \
  -o /tmp/vector_bmt_build/bmt_hnsw_core

/tmp/vector_bmt_build/bmt_hnsw_core

cat > "$CUBRID/conf/cubrid.conf" <<'CONF'
[common]
cubrid_port_id=19526
data_buffer_size=256M
log_buffer_size=32M
vector_cache_size=256M
vector_hnsw_ef_search=64
CONF

cat > "$CUBRID/conf/cubrid_broker.conf" <<'BCONF'
[broker]
MASTER_SHM_ID = 39421
ADMIN_LOG_FILE = log/broker/cubrid_broker.log

[%broker1]
SERVICE = ON
BROKER_PORT = 39420
MIN_NUM_APPL_SERVER = 4
MAX_NUM_APPL_SERVER = 16
APPL_SERVER_SHM_ID = 39420
LOG_DIR = log/broker/sql_log
ERROR_LOG_DIR = log/broker/error_log
SQL_LOG = OFF
TIME_TO_KILL = 120
SESSION_TIMEOUT = 300
KEEP_CONNECTION = AUTO
ACCESS_MODE = RW
BCONF

cleanup() {
  cubrid broker stop >/dev/null 2>&1 || true
  cubrid server stop bmtdb >/dev/null 2>&1 || true
  cubrid master stop >/dev/null 2>&1 || true
  cubrid deletedb bmtdb >/dev/null 2>&1 || true
  rm -rf "$CUBRID_DATABASES/bmtdb" /tmp/vector_bmt_build /tmp/vector_bmt_classes
}
trap cleanup EXIT

cubrid broker stop >/dev/null 2>&1 || true
cubrid server stop bmtdb >/dev/null 2>&1 || true
cubrid deletedb bmtdb >/dev/null 2>&1 || true
rm -rf "$CUBRID_DATABASES/bmtdb"
mkdir -p "$CUBRID_DATABASES/bmtdb"
(cd "$CUBRID_DATABASES/bmtdb" && cubrid createdb --db-volume-size=128M --log-volume-size=64M bmtdb en_US.utf8 >/dev/null)

cubrid server start bmtdb >/dev/null
cubrid broker start >/dev/null
sleep 1

javac -encoding UTF-8 -cp "$JDBC_JAR" -d /tmp/vector_bmt_classes "$SCRIPT_DIR/LiveEngineBmt.java"
java -cp "$JDBC_JAR:/tmp/vector_bmt_classes" LiveEngineBmt "jdbc:cubrid:localhost:39420:bmtdb:::?charset=utf-8"
