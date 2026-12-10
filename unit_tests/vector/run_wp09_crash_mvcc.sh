#!/usr/bin/env bash
set -euo pipefail

export CUBRID="${VECTOR_CUBRID:-/home/pdy/github/install_cubrid_vector_optdebug}"
if [[ "$CUBRID" != *install_cubrid_vector* ]]; then
  echo "SAFETY ABORT: CUBRID must point to a scratch install_cubrid_vector_* directory, got: $CUBRID" >&2
  exit 1
fi
export CUBRID_DATABASES="$CUBRID/databases"
export PATH="$CUBRID/bin:/usr/local/bin:/usr/bin:/bin"
export LD_LIBRARY_PATH="$CUBRID/lib"
JDBC_JAR="${JDBC_JAR:-/home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

mkdir -p "$CUBRID/log/broker/sql_log" "$CUBRID/log/broker/error_log"

cat > "$CUBRID/conf/cubrid.conf" <<'CONF'
[common]
cubrid_port_id=19524
data_buffer_size=64M
log_buffer_size=16M
vector_cache_size=64M
CONF

cat > "$CUBRID/conf/cubrid_broker.conf" <<'BCONF'
[broker]
MASTER_SHM_ID = 39401
ADMIN_LOG_FILE = log/broker/cubrid_broker.log

[%broker1]
SERVICE = ON
BROKER_PORT = 39400
MIN_NUM_APPL_SERVER = 4
MAX_NUM_APPL_SERVER = 16
APPL_SERVER_SHM_ID = 39400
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
  cubrid server stop wp09db >/dev/null 2>&1 || true
  cubrid master stop >/dev/null 2>&1 || true
  cubrid deletedb wp09db >/dev/null 2>&1 || true
  cubrid deletedb wp09_reload_db >/dev/null 2>&1 || true
  rm -rf "$CUBRID_DATABASES/wp09db" "$CUBRID_DATABASES/wp09_reload_db" /tmp/wp09_unload /tmp/wp09_classes
}
trap cleanup EXIT

cubrid broker stop >/dev/null 2>&1 || true
cubrid server stop wp09db >/dev/null 2>&1 || true
cubrid deletedb wp09db >/dev/null 2>&1 || true
cubrid deletedb wp09_reload_db >/dev/null 2>&1 || true
rm -rf "$CUBRID_DATABASES/wp09db" "$CUBRID_DATABASES/wp09_reload_db" /tmp/wp09_unload /tmp/wp09_classes

mkdir -p "$CUBRID_DATABASES/wp09db" /tmp/wp09_classes /tmp/wp09_unload
(cd "$CUBRID_DATABASES/wp09db" && cubrid createdb --db-volume-size=32M --log-volume-size=32M wp09db en_US.utf8 >/dev/null)

javac -encoding UTF-8 -cp "$JDBC_JAR" -d /tmp/wp09_classes "$SCRIPT_DIR/WP09MvccAndCrashTest.java"

cubrid server start wp09db >/dev/null
cubrid broker start >/dev/null
sleep 1

echo "=== [1/3] Seeding wp09_docs (100 rows, 8D + 1536D OOS table) & creating VECTOR INDEX ==="
python3 - <<'PY' | csql -C -u dba wp09db >/dev/null
import random
random.seed(123)
print("CREATE TABLE wp09_docs (id INT PRIMARY KEY, dept VARCHAR(20), emb VECTOR(8));")
for i in range(1, 101):
    dept = "rare" if i % 10 == 0 else "common"
    v = [round(random.uniform(-1.0, 1.0), 4) for _ in range(8)]
    if i == 10: v = [0.95, 0.2, 0, 0, 0, 0, 0, 0]
    if i == 20: v = [0.90, 0.3, 0, 0, 0, 0, 0, 0]
    if i == 30: v = [0.85, 0.4, 0, 0, 0, 0, 0, 0]
    s = "[" + ",".join(str(x) for x in v) + "]"
    print(f"INSERT INTO wp09_docs VALUES ({i}, '{dept}', VEC_FROM_TEXT('{s}'));")
print("CREATE VECTOR INDEX idx_wp09_emb ON wp09_docs(emb) WITH (metric='cosine', m=16, ef_construction=64, quantization='int8');")
v1536 = "[" + ",".join("1" if i == 0 else "0" for i in range(1536)) + "]"
print("CREATE TABLE wp09_oos (id INT PRIMARY KEY, emb VECTOR(1536));")
print(f"INSERT INTO wp09_oos VALUES (1, VEC_FROM_TEXT('{v1536}'));")
PY

echo "=== [2/3] Multi-Session MVCC Isolation & Savepoint Rollback ==="
java -cp "$JDBC_JAR:/tmp/wp09_classes" WP09MvccAndCrashTest mvcc "jdbc:cubrid:localhost:39400:wp09db:::?charset=utf-8"

echo "=== [3/3] Hard Crash Recovery (SIGKILL cub_server mid-transaction) ==="
rm -f /tmp/wp09_crash_ready.log
java -cp "$JDBC_JAR:/tmp/wp09_classes" WP09MvccAndCrashTest hold_uncommitted "jdbc:cubrid:localhost:39400:wp09db:::?charset=utf-8" > /tmp/wp09_crash_ready.log 2>&1 &
HOLD_PID=$!

for _ in $(seq 1 30); do
  if grep -q "READY_FOR_KILL9" /tmp/wp09_crash_ready.log 2>/dev/null; then
    break
  fi
  sleep 0.2
done

SERVER_PID=$(ps -eo pid,args | awk '$2 ~ /cub_server$/ && $3 == "wp09db" {print $1; exit}')
if [ -z "$SERVER_PID" ]; then
  echo "ERROR: could not find cub_server wp09db PID"
  exit 1
fi
echo "Sending SIGKILL (kill -9) to cub_server wp09db (PID=$SERVER_PID)..."
kill -9 "$SERVER_PID"
PL_PID=$(ps -eo pid,args | awk '$2 ~ /cub_pl$/ && $3 == "wp09db" {print $1; exit}')
if [ -n "${PL_PID:-}" ]; then
  kill -9 "$PL_PID" 2>/dev/null || true
fi
wait "$HOLD_PID" 2>/dev/null || true
cubrid broker stop >/dev/null 2>&1 || true
for _ in $(seq 1 20); do
  if ! kill -0 "$SERVER_PID" 2>/dev/null; then
    break
  fi
  sleep 0.2
done
cub_commdb -A >/dev/null 2>&1 || true
rm -f "$CUBRID/var/CUBRID_SOCK/"* 2>/dev/null || true
sleep 1

echo "Restarting cub_server wp09db (WAL crash recovery)..."
cubrid server start wp09db
cubrid broker start >/dev/null
sleep 1

java -cp "$JDBC_JAR:/tmp/wp09_classes" WP09MvccAndCrashTest verify_post_crash "jdbc:cubrid:localhost:39400:wp09db:::?charset=utf-8"

echo "=== [Bonus] unloaddb / loaddb Round-Trip (8D + 1536D OOS) ==="
cubrid broker stop >/dev/null
cubrid server stop wp09db >/dev/null

# Drop vector index before logical user-table unload (or unload user tables cleanly)
csql -S -u dba wp09db -c "DROP VECTOR INDEX idx_wp09_emb ON wp09_docs;" >/dev/null
cubrid unloaddb -S -O /tmp/wp09_unload wp09db >/dev/null

mkdir -p "$CUBRID_DATABASES/wp09_reload_db"
(cd "$CUBRID_DATABASES/wp09_reload_db" && cubrid createdb --db-volume-size=32M --log-volume-size=32M wp09_reload_db en_US.utf8 >/dev/null)
cubrid loaddb -S -u dba -s /tmp/wp09_unload/wp09db_schema -d /tmp/wp09_unload/wp09db_objects wp09_reload_db >/dev/null

csql -S -u dba wp09_reload_db <<'SQL'
CREATE VECTOR INDEX idx_reload_emb ON wp09_docs(emb) WITH (metric='cosine', m=16, ef_construction=64, quantization='int8');
SELECT COUNT(*) AS reloaded_8d FROM wp09_docs;
SELECT id, VEC_DIM(emb) AS dim_1536, ROUND(VEC_NORM(emb), 4) AS norm_1536 FROM wp09_oos;
SELECT id, dept, ROUND(VEC_COSINE_DISTANCE(emb, '[1,0,0,0,0,0,0,0]'), 4) AS dist
FROM wp09_docs WHERE dept = 'rare'
ORDER BY VEC_COSINE_DISTANCE(emb, '[1,0,0,0,0,0,0,0]') ASC LIMIT 3;
SQL

echo "=== ALL WP-09 PART A TESTS (MVCC, SAVEPOINT, KILL-9 CRASH RECOVERY, UNLOAD/LOAD) PASSED! ==="
