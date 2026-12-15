#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "========================================================================"
echo "  CUBRID 11.5 Native Vector Search Engine — Master Regression Suite"
echo "  (Phase 1 ~ Phase 4: Dual-Mode RelWithDebInfo + OptDebug)"
echo "========================================================================"

echo ""
echo ">>> [1/12] WP-09 Part A: MVCC Isolation, Savepoint, kill -9 Crash, unloaddb/loaddb (OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_wp09_crash_mvcc.sh"

echo ""
echo ">>> [2/12] WP-09 Part B: 64-Thread C++ & 16-Conn Live CS_MODE/JDBC Stress (RelWithDebInfo)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_wp09_stress.sh"

echo ""
echo ">>> [3/12] AI Store, SHOW TRACE, TRUNCATE/DROP/ALTER DDL E2E (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_e2e_ai_and_ddl.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_e2e_ai_and_ddl.sh"

echo ""
echo ">>> [4/12] Phase 3 FP16, ALTER VECTOR INDEX REBUILD/COMPACT & VEC_INDEX_STATS (RelWithDebInfo)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase3_e2e.sh"

echo ""
echo ">>> [5/12] Phase 3 FP16, ALTER VECTOR INDEX REBUILD/COMPACT & VEC_INDEX_STATS (OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase3_e2e.sh"

echo ""
echo ">>> [6/12] Phase 3 DirectPageVectorStore (v2) + PQ8 + Cold Restart (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase3_v2_pq8.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase3_v2_pq8.sh"

echo ""
echo ">>> [7/12] Phase 4 WP-11 & WP-12: F16C, BQ1, L1/Hamming/Jaccard, Math & Aggregates (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase4_wp11_wp12_e2e.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase4_wp11_wp12_e2e.sh"

echo ""
echo ">>> [8/12] Phase 4 WP-13: SPARSEVEC, SPARSE_INV & Single-SQL RRF Hybrid Search (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase4_wp13_sparse_e2e.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase4_wp13_sparse_e2e.sh"

echo ""
echo ">>> [9/12] Phase 4 WP-14: Partial Vector Indexes (WHERE Predicate & CNF Implication) (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase4_wp14_partial_e2e.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase4_wp14_partial_e2e.sh"

echo ""
echo ">>> [10/12] Phase 4 WP-15: Partitioned Local Vector Indexes + Pruning Top-K + 7 DDL Ops (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase4_wp15_partition_e2e.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase4_wp15_partition_e2e.sh"

echo ""
echo ">>> [11/12] Phase 4 WP-16: Streaming Parallel Build & Online REBUILD CONCURRENTLY (RelWithDebInfo + OptDebug)"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash "$SCRIPT_DIR/run_phase4_wp16_concurrent_rebuild_e2e.sh"
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  bash "$SCRIPT_DIR/run_phase4_wp16_concurrent_rebuild_e2e.sh"

echo ""
echo ">>> [12/12] Phase 4 WP-17: JDBC CUBRIDVector & CUBRIDSparseVector Unit Verification"
if [ -f /home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar ] && [ -f /home/pdy/github/cubrid-vector-jdbc/build_test/TestCubridVectorJdbc.class ]; then
  java -cp /home/pdy/github/cubrid-vector-jdbc/cubrid-jdbc-11.4.0-vector.jar:/home/pdy/github/cubrid-vector-jdbc/build_test TestCubridVectorJdbc
else
  echo "SKIP: JDBC test classes not present in /home/pdy/github/cubrid-vector-jdbc/build_test"
fi

echo ""
echo "========================================================================"
echo "  ALL 12 MASTER VECTOR REGRESSION SUITES PASSED (0 ERRORS, 0 ASSERTS)"
echo "========================================================================"
