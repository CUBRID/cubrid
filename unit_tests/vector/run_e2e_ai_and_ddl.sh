#!/usr/bin/env bash
set -euo pipefail

# Strict isolation guard: NEVER touch /home/pdy/CUBRID!
export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "ABORT: refusing to use non-scratch CUBRID=$CUBRID" >&2
  exit 1
fi

export CUBRID_DATABASES="/tmp/cubrid_e2e_ai_ddl_db"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"

# Use system javac/java (CubridEmbeddingStore is JDK 8..21 compatible)
JAVAC_BIN="$(command -v javac)"
JAVA_BIN="$(command -v java)"

JDBC_JAR="${VECTOR_JDBC_JAR:-/home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar}"
STORE_SRC="${VECTOR_STORE_SRC:-/home/pdy/github/cubrid_vector_extras/contrib/spring-ai-cubrid-store/src/main/java/org/cubrid/ai/vector/CubridEmbeddingStore.java}"
TEST_SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/VectorAiAndDdlE2ETest.java"
if [[ ! -f "$STORE_SRC" ]]; then
  echo "SKIP: CubridEmbeddingStore.java not found at $STORE_SRC (set VECTOR_STORE_SRC to run Java AI store E2E)."
  exit 0
fi
WORK_DIR="/tmp/e2e_ai_ddl_classes"
DB_NAME="e2evec"
MASTER_PORT=19623
BROKER_PORT=39600
SHM_ID=39601

cleanup() {
  set +e
  cubrid broker stop >/dev/null 2>&1 || true
  cubrid server stop "$DB_NAME" >/dev/null 2>&1 || true
  cubrid master stop >/dev/null 2>&1 || true
  pkill -f "cub_pl $DB_NAME" >/dev/null 2>&1 || true
  rm -rf "$CUBRID_DATABASES" "$WORK_DIR" "$CUBRID/var/CUBRID_SOCK/"*
}
trap cleanup EXIT
cleanup

mkdir -p "$CUBRID_DATABASES/$DB_NAME" "$WORK_DIR" "$CUBRID/var/CUBRID_SOCK" \
         "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log"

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

echo "=== Creating fresh RelWithDebInfo DB ($DB_NAME) ==="
(cd "$CUBRID_DATABASES/$DB_NAME" && cubrid createdb --db-volume-size=64M --log-volume-size=32M "$DB_NAME" en_US.utf8 >/dev/null)

echo "=== Starting CUBRID 11.5 server & broker ==="
cubrid server start "$DB_NAME" >/dev/null
cubrid broker start >/dev/null
sleep 1

echo "=== Compiling CubridEmbeddingStore + VectorAiAndDdlE2ETest ($JAVAC_BIN) ==="
"$JAVAC_BIN" -encoding UTF-8 -cp "$JDBC_JAR" -d "$WORK_DIR" "$STORE_SRC" "$TEST_SRC"

echo "=== Running Live E2E Test ==="
"$JAVA_BIN" -cp "$WORK_DIR:$JDBC_JAR" VectorAiAndDdlE2ETest "jdbc:cubrid:localhost:${BROKER_PORT}:${DB_NAME}:::?charset=utf-8"
