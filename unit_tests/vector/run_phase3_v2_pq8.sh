#!/usr/bin/env bash
set -euo pipefail

# Strict isolation guard: NEVER touch /home/pdy/CUBRID!
export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "ABORT: refusing to use non-scratch CUBRID=$CUBRID" >&2
  exit 1
fi

export CUBRID_DATABASES="/tmp/cubrid_phase3_v2_db"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"

SRC_ROOT="/home/pdy/github/cubrid-vector-dev"
JDBC_JAR="/home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar"
WORK_DIR="/tmp/phase3_v2_work"
DB_NAME="p3v2db"
MASTER_PORT=19643
BROKER_PORT="${VECTOR_BROKER_PORT:-29620}"
SHM_ID=29621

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

javac -encoding UTF-8 -cp "$JDBC_JAR" -d "$WORK_DIR" "$SRC_ROOT/unit_tests/vector/Phase3DirectPageAndPq8Test.java"
JDBC_URL="jdbc:cubrid:localhost:${BROKER_PORT}:${DB_NAME}:::?charset=utf-8"

java -cp "$WORK_DIR:$JDBC_JAR" Phase3DirectPageAndPq8Test build "$JDBC_URL"

# Cold restart with vector_cache_size=0 to prove DirectPageVectorStore NodeSlotDirectory + PQ8 reload!
cubrid broker stop >/dev/null
cubrid server stop "$DB_NAME" >/dev/null
sed -i 's/vector_cache_size=64M/vector_cache_size=0/' "$CUBRID/conf/cubrid.conf"
cubrid server start "$DB_NAME" >/dev/null
cubrid broker start >/dev/null
sleep 1

java -cp "$WORK_DIR:$JDBC_JAR" Phase3DirectPageAndPq8Test cold_verify "$JDBC_URL"
