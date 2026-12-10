#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "========================================================================"
echo "  CUBRID 11.5 Native Vector Search Engine — Master Regression Suite"
echo "========================================================================"

echo ""
echo ">>> [1/5] WP-09 Part A: MVCC Isolation, Savepoint, kill -9 Crash, unloaddb/loaddb (OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_wp09_crash_mvcc.sh"

echo ""
echo ">>> [2/5] WP-09 Part B: 64-Thread C++ & 16-Conn Live CS_MODE/JDBC Stress (RelWithDebInfo)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_wp09_stress.sh"

echo ""
echo ">>> [3/5] AI Store, SHOW TRACE, TRUNCATE/DROP/ALTER DDL E2E (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_e2e_ai_and_ddl.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_e2e_ai_and_ddl.sh"

echo ""
echo ">>> [4/5] Phase 3 FP16, ALTER VECTOR INDEX REBUILD/COMPACT & VEC_INDEX_STATS (RelWithDebInfo)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase3_e2e.sh"

echo ""
echo ">>> [5/6] Phase 3 FP16, ALTER VECTOR INDEX REBUILD/COMPACT & VEC_INDEX_STATS (OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase3_e2e.sh"

echo ""
echo ">>> [6/6] Phase 3 DirectPageVectorStore (v2) + PQ8 + Cold Restart (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase3_v2_pq8.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase3_v2_pq8.sh"

echo ""
echo "========================================================================"
echo "  ALL 6 MASTER VECTOR REGRESSION SUITES PASSED (0 ERRORS, 0 ASSERTS)"
echo "========================================================================"
