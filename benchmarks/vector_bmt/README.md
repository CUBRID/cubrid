# CUBRID 11.5 Native Vector Search Engine — BMT & Verification Suite (`WP-09` / `WP-10`)

Reproducible stress, crash-recovery, MVCC isolation, and performance benchmark suite for the CUBRID 11.5 Native Vector Search Engine (`VECTOR(N)`, AVX2/AVX-512 SIMD, HNSW `AuxTableVectorStore`, `VectorGraphCache`, `TxVectorDelta`, `S_VECTOR_SCAN`).

## How to Run

> Always point `VECTOR_CUBRID` at a scratch installation (`install_cubrid_vector_optdebug` or `install_cubrid_vector_release`), never at a live production `$CUBRID`.

```bash
# 1. WP-09 Part A: Multi-Session MVCC Isolation, SAVEPOINT, Hard SIGKILL Crash Recovery, unloaddb/loaddb
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_optdebug \
  ./unit_tests/vector/run_wp09_crash_mvcc.sh

# 2. WP-09 Part B: 64-Thread C++ HNSW/Cache/TxDelta Stress & 16-Connection Live CS_MODE/JDBC Stress
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  ./unit_tests/vector/run_wp09_stress.sh

# 3. WP-10: SIMD Microbench + 50K(128D)/20K(1536D) Core HNSW BMT + Live CUBRID 11.5 RelWithDebInfo CS_MODE/OOS BMT
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  ./benchmarks/vector_bmt/run_vector_bmt.sh
```

## Observed Results (RHEL 8, x86_64 AVX2+FMA, 16 vCPU, 62 GiB RAM)

### 1. SIMD Kernel Microbenchmark (`dim = 1536`, active ISA = `AVX2_FMA`)
| Operation | Scalar | `AVX2_FMA` | Speedup |
|---|---:|---:|---:|
| FP32 Cosine | 0.88 M vec/s | **4.29 M vec/s** | **4.85x** |
| FP32 L2 | 0.92 M vec/s | **4.55 M vec/s** | **4.95x** |
| INT8 Cosine | — | **3.36 M vec/s** | **3.81x** vs FP32 Scalar |

### 2. HNSW Core Scale Benchmark (`INT8` + 2-Stage FP32 Exact Re-Ranking)
| Dataset | Build (8T) | Memory (FP32 → INT8 Cache) | Selectivity | Recall@10 | Full-K | P50 | P95 | 8T QPS |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **50,000 × 128D** (`M=16, efC=100, efS=64`) | 3.51 s (14,238 vec/s) | 24.4 MB → 24.8 MB | 100% | **0.996** | 50/50 | **0.509 ms** | **0.527 ms** | **15,565 QPS** |
| 50,000 × 128D | — | — | 50% | **0.998** | 50/50 | 0.741 ms | 16.402 ms | — |
| 50,000 × 128D | — | — | 10% | **1.000** | 50/50 | 14.959 ms | 15.844 ms | — |
| 50,000 × 128D | — | — | 2% | **1.000** | 50/50 | 14.614 ms | 15.816 ms | — |
| **20,000 × 1536D** (`M=16, efC=64, efS=64`) | 6.02 s (3,322 vec/s) | **117.2 MB → 36.8 MB (3.18x)** | 100% | **1.000** | 40/40 | **0.527 ms** | **0.557 ms** | **14,329 QPS** |
| 20,000 × 1536D | — | — | 50% | **1.000** | 40/40 | 0.587 ms | 27.792 ms | — |
| 20,000 × 1536D | — | — | 10% | **1.000** | 40/40 | 27.418 ms | 28.310 ms | — |
| 20,000 × 1536D | — | — | 2% | **1.000** | 40/40 | 25.790 ms | 27.007 ms | — |

### 3. Live CUBRID 11.5 (`RelWithDebInfo`) CS_MODE / JDBC End-to-End BMT
| Workload | Index Build | Mode C (Seq SIMD) P50 / P95 | `S_VECTOR_SCAN` P50 / P95 | Speedup | Recall@10 |
|---|---:|---:|---:|---:|---:|
| **5,000 × 128D** Unfiltered Top-10 | 0.54 s | 5.85 ms / 6.04 ms | **0.28 ms / 0.32 ms** | **20.58x** | **1.000** |
| 5,000 × 128D Filtered 10% (`med`) | — | 0.82 ms / 0.84 ms | 0.83 ms / 3.14 ms | 0.99x | **1.000** |
| 5,000 × 128D Filtered 2% (`rare`) | — | 0.48 ms / 0.55 ms | 3.28 ms / 3.50 ms | 0.15x (use Mode A B-tree Pre-Filter for `<= 2000` rows) | **1.000** (`30/30` Full-K) |
| **1,000 × 1536D (OOS)** Unfiltered Top-10 | 0.42 s | 8.27 ms / 8.45 ms | **0.40 ms / 0.55 ms** | **20.47x** | **0.990** |

### 4. WP-09 Reliability & Concurrency Gates
- **Multi-Session MVCC Isolation & `SAVEPOINT` Rollback** (`OptDebug`): PASS (RYOW via `TxVectorDelta`, concurrent reader sees 0 uncommitted rows, `ROLLBACK TO SAVEPOINT` & full `ROLLBACK` leave 0 ghost nodes).
- **Hard `SIGKILL` (`kill -9`) Crash Recovery** (`OptDebug` `cub_server`): PASS (committed row `8001` survived & indexed by `S_VECTOR_SCAN`; uncommitted row `8002` cleanly rolled back by WAL recovery).
- **`unloaddb` / `loaddb` Round-Trip (`8D` + `1536D` OOS)**: PASS (100% row/norm/dim fidelity + post-reload `CREATE VECTOR INDEX` & `S_VECTOR_SCAN`).
- **64-Thread Core Concurrency Stress** (48 readers + 12 writers + 4 HA epoch invalidators, 512 KB cache budget, 1.68M LRU evictions): PASS in 723.8 ms (**0 deadlocks, 0 errors**).
- **16-Connection Live CS_MODE / JDBC Read+Write Stress** (`RelWithDebInfo`, 360 filtered queries + 60 concurrent DML txns): PASS in 438.9 ms (**0 deadlocks, 0 errors**).
