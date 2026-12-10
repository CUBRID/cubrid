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

echo "=== [1/2] Compiling & Running 64-Thread C++ HNSW/Cache/TxDelta Concurrency Stress ==="
mkdir -p /tmp/wp09_stress_build
INC_FLAGS="-I$REPO_ROOT/src/base -I$REPO_ROOT/src/storage/vector -I$REPO_ROOT/src/compat -I$REPO_ROOT/src/storage -I/home/pdy/github/build_cubrid_vector_release"
g++ -std=c++17 -O2 -mavx2 -mfma $INC_FLAGS -c "$REPO_ROOT/src/base/vector_simd_avx2.cpp" -o /tmp/wp09_stress_build/avx2.o
g++ -std=c++17 -O2 -mavx512f -mavx512vl $INC_FLAGS -c "$REPO_ROOT/src/base/vector_simd_avx512.cpp" -o /tmp/wp09_stress_build/avx512.o
g++ -std=c++17 -O2 -pthread -Wall -Wextra -Werror -DSA_MODE $INC_FLAGS \
  "$SCRIPT_DIR/test_vector_stress_64t.cpp" \
  "$REPO_ROOT/src/base/vector_type.cpp" \
  "$REPO_ROOT/src/base/vector_simd.cpp" \
  "$REPO_ROOT/src/storage/vector/vector_pq.cpp" \
  "$REPO_ROOT/src/storage/vector/vector_graph_cache.cpp" \
  "$REPO_ROOT/src/storage/vector/hnsw_engine.cpp" \
  /tmp/wp09_stress_build/avx2.o /tmp/wp09_stress_build/avx512.o \
  -o /tmp/wp09_stress_build/test_vector_stress_64t
/tmp/wp09_stress_build/test_vector_stress_64t

echo "=== [2/2] Running 16-Connection Live CS_MODE / JDBC Read+Write Stress (RelWithDebInfo) ==="
mkdir -p "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log" /tmp/wp09_stress_classes

cat > "$CUBRID/conf/cubrid.conf" <<'CONF'
[common]
cubrid_port_id=19525
data_buffer_size=128M
log_buffer_size=16M
vector_cache_size=64M
max_clients=64
CONF

cat > "$CUBRID/conf/cubrid_broker.conf" <<'BCONF'
[broker]
MASTER_SHM_ID = 39411
ADMIN_LOG_FILE = log/broker/cubrid_broker.log

[%broker1]
SERVICE = ON
BROKER_PORT = 39410
MIN_NUM_APPL_SERVER = 8
MAX_NUM_APPL_SERVER = 24
APPL_SERVER_SHM_ID = 39410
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
  cubrid server stop wp09stress >/dev/null 2>&1 || true
  cubrid master stop >/dev/null 2>&1 || true
  cubrid deletedb wp09stress >/dev/null 2>&1 || true
  rm -rf "$CUBRID_DATABASES/wp09stress" /tmp/wp09_stress_build /tmp/wp09_stress_classes
}
trap cleanup EXIT

cubrid broker stop >/dev/null 2>&1 || true
cubrid server stop wp09stress >/dev/null 2>&1 || true
cubrid deletedb wp09stress >/dev/null 2>&1 || true
rm -rf "$CUBRID_DATABASES/wp09stress"
mkdir -p "$CUBRID_DATABASES/wp09stress"
(cd "$CUBRID_DATABASES/wp09stress" && cubrid createdb --db-volume-size=32M --log-volume-size=32M wp09stress en_US.utf8 >/dev/null)

cubrid server start wp09stress >/dev/null
cubrid broker start >/dev/null
sleep 1

python3 - <<'PY' | csql -C -u dba wp09stress >/dev/null
import random
random.seed(999)
print("CREATE TABLE stress_docs (id INT PRIMARY KEY, grp VARCHAR(16), emb VECTOR(8));")
for i in range(1, 201):
    grp = "g0" if i % 2 == 0 else "g1"
    v = [round(random.uniform(-1.0, 1.0), 4) for _ in range(8)]
    s = "[" + ",".join(str(x) for x in v) + "]"
    print(f"INSERT INTO stress_docs VALUES ({i}, '{grp}', VEC_FROM_TEXT('{s}'));")
print("CREATE VECTOR INDEX idx_stress_emb ON stress_docs(emb) WITH (metric='cosine', m=16, ef_construction=64, quantization='int8');")
PY

javac -encoding UTF-8 -cp "$JDBC_JAR" -d /tmp/wp09_stress_classes "$SCRIPT_DIR/WP09ConcurrencyStressTest.java"
java -cp "$JDBC_JAR:/tmp/wp09_stress_classes" WP09ConcurrencyStressTest "jdbc:cubrid:localhost:39410:wp09stress:::?charset=utf-8"
