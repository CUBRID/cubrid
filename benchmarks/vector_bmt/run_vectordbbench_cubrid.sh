#!/usr/bin/env bash
set -euo pipefail

export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_release}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "SAFETY ABORT: VECTOR_CUBRID must point to an isolated install_cubrid_vector_* directory, got: $CUBRID" >&2
  exit 1
fi
export CUBRID_DATABASES="$CUBRID/databases"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"
export CUBRID_CCI_LIB="$CUBRID/lib/libcascci.so"

VDBBENCH_BIN="${VDBBENCH_BIN:-/home/pdy/github/venv_vdbbench/bin/vectordbbench}"
DB_NAME="vdbbench"
BROKER_PORT=39560
MASTER_PORT=19560

mkdir -p "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log"

# Back up existing conf files if present
CONF_BAK=""
BCONF_BAK=""
if [ -f "$CUBRID/conf/cubrid.conf" ]; then
  CONF_BAK=$(mktemp /tmp/cubrid_conf_vdb.XXXXXX)
  cp "$CUBRID/conf/cubrid.conf" "$CONF_BAK"
fi
if [ -f "$CUBRID/conf/cubrid_broker.conf" ]; then
  BCONF_BAK=$(mktemp /tmp/cubrid_bconf_vdb.XXXXXX)
  cp "$CUBRID/conf/cubrid_broker.conf" "$BCONF_BAK"
fi

cleanup() {
  cubrid broker stop >/dev/null 2>&1 || true
  cubrid server stop "$DB_NAME" >/dev/null 2>&1 || true
  pkill -f "cub_server $DB_NAME" >/dev/null 2>&1 || true
  cubrid deletedb "$DB_NAME" >/dev/null 2>&1 || true
  rm -rf "$CUBRID_DATABASES/$DB_NAME"
  if [ -n "$CONF_BAK" ] && [ -f "$CONF_BAK" ]; then
    mv "$CONF_BAK" "$CUBRID/conf/cubrid.conf"
  fi
  if [ -n "$BCONF_BAK" ] && [ -f "$BCONF_BAK" ]; then
    mv "$BCONF_BAK" "$CUBRID/conf/cubrid_broker.conf"
  fi
}
trap cleanup EXIT

cat > "$CUBRID/conf/cubrid.conf" <<CONF
[common]
cubrid_port_id=${MASTER_PORT}
data_buffer_size=2G
log_buffer_size=128M
max_clients=128
vector_cache_size=1G
vector_hnsw_ef_search=150
vector_build_threads=8
vector_build_memory_limit=2G
CONF

cat > "$CUBRID/conf/cubrid_broker.conf" <<BCONF
[broker]
MASTER_SHM_ID = 39561
ADMIN_LOG_FILE = log/broker/cubrid_broker.log

[%broker1]
SERVICE = ON
BROKER_PORT = ${BROKER_PORT}
MIN_NUM_APPL_SERVER = 8
MAX_NUM_APPL_SERVER = 64
APPL_SERVER_SHM_ID = 39560
LOG_DIR = log/broker/sql_log
ERROR_LOG_DIR = log/broker/error_log
SQL_LOG = OFF
TIME_TO_KILL = 600
SESSION_TIMEOUT = 1200
KEEP_CONNECTION = AUTO
ACCESS_MODE = RW
BCONF

echo "=== Cleaning & Creating Isolated CUBRID 11.5 Vector DB ($DB_NAME) ==="
cubrid broker stop >/dev/null 2>&1 || true
cubrid server stop "$DB_NAME" >/dev/null 2>&1 || true
pkill -f "cub_server $DB_NAME" >/dev/null 2>&1 || true
sleep 1
cubrid deletedb "$DB_NAME" >/dev/null 2>&1 || true
rm -rf "$CUBRID_DATABASES/$DB_NAME"
mkdir -p "$CUBRID_DATABASES/$DB_NAME"
(cd "$CUBRID_DATABASES/$DB_NAME" && cubrid createdb --db-volume-size=2G --log-volume-size=512M "$DB_NAME" en_US.utf8 >/dev/null)

cubrid server start "$DB_NAME"
cubrid broker start
sleep 1

CASE_TYPE="${CASE_TYPE:-Performance1536D50K}"
CONCURRENCY_LIST="${NUM_CONCURRENCY:-1,4,8,16}"
CONCURRENCY_DURATION="${CONCURRENCY_DURATION:-15}"
QUANTIZATIONS="${QUANTIZATIONS:-FP16 INT8 BQ1}"

for Q in $QUANTIZATIONS; do
  STORAGE="AUX_TABLE"
  if [ "$Q" = "INT8" ]; then
    STORAGE="DIRECT_PAGE"
  fi
  echo ""
  echo "========================================================================"
  echo "  VectorDBBench Official Run: $CASE_TYPE | CUBRID 11.5 HNSW | Q=$Q | STORAGE=$STORAGE"
  echo "========================================================================"
  "$VDBBENCH_BIN" cubridhnsw \
    --case-type "$CASE_TYPE" \
    --host localhost \
    --port "$BROKER_PORT" \
    --db-name "$DB_NAME" \
    --user-name dba \
    --password "" \
    --table-name "vdb_${Q,,}" \
    --db-label "cubrid115_${Q,,}_${STORAGE,,}" \
    --m 16 \
    --ef-construction 100 \
    --ef-search 150 \
    --quantization "$Q" \
    --storage "$STORAGE" \
    --parallel 8 \
    --k 100 \
    --insert-batch-size 1000 \
    --load-concurrency 4 \
    --num-concurrency "$CONCURRENCY_LIST" \
    --concurrency-duration "$CONCURRENCY_DURATION"
done
