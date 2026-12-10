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

## Observed Results (RHEL 8, x86_64 AVX2+FMA+F16C, 16 vCPU, 62 GiB RAM)

### 1. SIMD Kernel Microbenchmark (`dim = 1536`, active ISA = `AVX2_FMA_F16C`)
| Operation | Scalar | `AVX2_FMA_F16C` | Speedup |
|---|---:|---:|---:|
| FP32 Cosine | 0.87 M vec/s | **4.27 M vec/s** | **4.88x** |
| FP32 L2 | 0.91 M vec/s | **4.52 M vec/s** | **4.96x** |
| **FP16 Cosine (`F16C`)** | — | **4.25 M vec/s** | **4.86x** vs FP32 Scalar |
| INT8 Cosine | — | **3.27 M vec/s** | **3.75x** vs FP32 Scalar |
| **BQ1 Asym LUT (32x)** | — | **7.67 M vec/s** | **8.78x** vs FP32 Scalar |
| **BQ1 Sym Popcnt (32x)** | — | **16.16 M vec/s** | **18.49x** vs FP32 Scalar |

### 2. Phase 4 5-Quantization Comparison Matrix (`10,000` vectors, COSINE, `M=16, efC=64, efS=64`, 8T Build + 2-Stage FP32 Rerank)
| Dataset | Quantization | Build (8T) | Graph Cache | Recall@10 | P50 Latency | 1T QPS |
|---|---|---:|---:|---:|---:|---:|
| **10,000 × 128D** | `FP32` | 0.44 s | 8.6 MB | **1.0000** | 0.124 ms | 8,092 |
| 10,000 × 128D | **`FP16` (`F16C`)** | **0.42 s** | 6.2 MB | **0.9980** | **0.087 ms** | **11,189** |
| 10,000 × 128D | `INT8` | 0.51 s | 5.0 MB | **1.0000** | 0.103 ms | 9,672 |
| 10,000 × 128D | `PQ8` | 1.48 s | 4.0 MB | **0.9980** | 0.155 ms | 6,186 |
| 10,000 × 128D | **`BQ1`** | **0.32 s** | **3.9 MB** | **0.9780** | 0.185 ms | 5,365 |
| **10,000 × 1536D** | `FP32` | 2.05 s | 62.3 MB | **1.0000** | 0.228 ms | 4,312 |
| 10,000 × 1536D | **`FP16` (`F16C`)** | **1.90 s** | 33.0 MB | **1.0000** | **0.199 ms** | **4,956** |
| 10,000 × 1536D | `INT8` | 2.65 s | 18.4 MB | **0.9980** | 0.247 ms | 3,965 |
| 10,000 × 1536D | `PQ8` (64x vec) | 8.28 s | **4.7 MB** | 0.9460 | 0.388 ms | 2,590 |
| 10,000 × 1536D | **`BQ1` (32x vec)** | **0.83 s** | 5.6 MB | **0.9840** | 0.598 ms | 1,643 |

### 3. HNSW Core Scale Benchmark (`INT8` + 2-Stage FP32 Exact Re-Ranking)
| Dataset | Build (8T) | Memory (FP32 → INT8 Cache) | Selectivity | Recall@10 | Full-K | P50 | P95 | 8T QPS |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **50,000 × 128D** (`M=16, efC=100, efS=64`) | 3.63 s (13,788 vec/s) | 24.4 MB → 24.8 MB | 100% | **0.976** | 50/50 | **0.510 ms** | **0.538 ms** | **15,866 QPS** |
| 50,000 × 128D | — | — | 50% | **0.978** | 50/50 | 0.676 ms | 15.635 ms | — |
| 50,000 × 128D | — | — | 10% | **1.000** | 50/50 | 14.673 ms | 15.409 ms | — |
| 50,000 × 128D | — | — | 2% | **1.000** | 50/50 | 14.725 ms | 15.691 ms | — |
| **20,000 × 1536D** (`M=16, efC=64, efS=64`) | 6.11 s (3,274 vec/s) | **117.2 MB → 36.8 MB (3.18x)** | 100% | **1.000** | 40/40 | **0.503 ms** | **0.548 ms** | **15,524 QPS** |
| 20,000 × 1536D | — | — | 50% | **1.000** | 40/40 | 0.681 ms | 26.496 ms | — |
| 20,000 × 1536D | — | — | 10% | **1.000** | 40/40 | 25.585 ms | 26.292 ms | — |
| 20,000 × 1536D | — | — | 2% | **1.000** | 40/40 | 26.086 ms | 27.598 ms | — |

### 4. Live CUBRID 11.5 (`RelWithDebInfo`) CS_MODE / JDBC End-to-End BMT
| Workload | Index Build | Mode C (Seq SIMD) P50 / P95 | `S_VECTOR_SCAN` P50 / P95 | Speedup | Recall@10 |
|---|---:|---:|---:|---:|---:|
| **5,000 × 128D** Unfiltered Top-10 | **0.37 s** | 5.99 ms / 6.26 ms | **0.35 ms / 0.44 ms** | **17.19x** | **1.000** |
| 5,000 × 128D Filtered 10% (`med`) | — | 0.86 ms / 0.87 ms | 3.00 ms / 3.30 ms | 0.29x | **1.000** |
| 5,000 × 128D Filtered 2% (`rare`) | — | 0.50 ms / 0.63 ms | 3.78 ms / 4.13 ms | 0.13x (use Mode A B-tree Pre-Filter for `<= 2000` rows) | **1.000** (`30/30` Full-K) |
| **1,000 × 1536D (OOS)** Unfiltered Top-10 | **0.26 s** | 8.41 ms / 8.54 ms | **0.43 ms / 0.56 ms** | **19.56x** | **1.000** |

### 5. Official Zilliz VectorDBBench (`Performance1536D50K` — Real OpenAI 50,000 × 1536D, COSINE, Top-100)
Reproducible via `./benchmarks/vector_bmt/run_vectordbbench_cubrid.sh` using our native C `libcascci.so` VectorDBBench adapter (`contrib/patches/vectordbbench-cubrid.patch`, `M=16, efC=100, efS=150, PARALLEL=8`, concurrency `1,4,8,16`, 15s/step, 100% end-to-end TCP/Broker/CAS/MVCC/OOS/HNSW).

| CUBRID 11.5 Config | Insert (50K) | Build (8T) | Total Load | Graph Cache | **Recall@100** | **NDCG** | Serial P50 / P95 / P99 | **Max QPS (16c)** | 16c P50 / P99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`INT8` + `DIRECT_PAGE` (v2)** | 13.17 s | 28.53 s | 41.71 s | **91.9 MiB** | **0.9847** | 0.9874 | 5.30 / 6.20 / 6.50 ms | **1,599.24 QPS** | 9.02 / 25.47 ms |
| **`FP16` (`F16C`) + `AUX_TABLE`** | 12.31 s | 25.49 s | 37.80 s | 165.2 MiB | **0.9848** | 0.9875 | **5.00 / 5.80 / 6.10 ms** | **1,469.11 QPS** | 9.56 / 29.46 ms |
| **`BQ1` (32x) + `AUX_TABLE`** | 13.49 s | **9.80 s** | **23.29 s** | **28.0 MiB** | **0.9971** | **0.9976** | 21.10 / 21.80 / 22.20 ms | **362.50 QPS** | 41.53 / 80.96 ms |

- **Concurrency Scaling (`INT8` + `DIRECT_PAGE`)**: `1c` = `179.3 QPS` (`5.63 ms`) → `4c` = `682.4 QPS` (`5.90 ms`) → `8c` = `1,178.0 QPS` (`6.75 ms`) → `16c` = **`1,599.2 QPS`** (`9.02 ms`).
- **Concurrency Scaling (`FP16` `F16C` + `AUX_TABLE`)**: `1c` = `197.0 QPS` (`5.14 ms`) → `4c` = `689.7 QPS` (`5.82 ms`) → `8c` = `1,179.3 QPS` (`6.78 ms`) → `16c` = **`1,469.1 QPS`** (`9.56 ms`).
- **Cache Health**: `362,972,607` cache hits, `0` evictions, `100.00%` hit ratio, `0` failed queries across all concurrency levels.

### 6. WP-09 Reliability & Concurrency Gates
- **Multi-Session MVCC Isolation & `SAVEPOINT` Rollback** (`OptDebug`): PASS (RYOW via `TxVectorDelta`, concurrent reader sees 0 uncommitted rows, `ROLLBACK TO SAVEPOINT` & full `ROLLBACK` leave 0 ghost nodes).
- **Hard `SIGKILL` (`kill -9`) Crash Recovery** (`OptDebug` `cub_server`): PASS (committed row `8001` survived & indexed by `S_VECTOR_SCAN`; uncommitted row `8002` cleanly rolled back by WAL recovery).
- **`unloaddb` / `loaddb` Round-Trip (`8D` + `1536D` OOS)**: PASS (100% row/norm/dim fidelity + post-reload `CREATE VECTOR INDEX` & `S_VECTOR_SCAN`).
- **64-Thread Core Concurrency Stress** (48 readers + 12 writers + 4 HA epoch invalidators, 512 KB cache budget, 1.68M LRU evictions): PASS in 723.8 ms (**0 deadlocks, 0 errors**).
- **16-Connection Live CS_MODE / JDBC Read+Write Stress** (`RelWithDebInfo`, 360 filtered queries + 60 concurrent DML txns): PASS in 438.9 ms (**0 deadlocks, 0 errors**).
