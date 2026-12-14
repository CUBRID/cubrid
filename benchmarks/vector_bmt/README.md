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
Reproducible via `./benchmarks/vector_bmt/run_vectordbbench_cubrid.sh` using our native C `libcascci.so` VectorDBBench adapter (`contrib/patches/vectordbbench-cubrid.patch`, concurrency `1,4,8,16`, 15s/step, 100% end-to-end TCP/Broker/CAS/MVCC/OOS/HNSW).

#### 5-A. Pure Out-of-the-Box Default Comparison (ZERO Server/Index/Search Tuning on BOTH Engines)
- **CUBRID 11.5 (Default)**: Shipped `conf/cubrid.conf` (`data_buffer_size=512M`, `vector_cache_size=256M`, `ef_search=40`, `iterative_scan=2`), DDL `CREATE VECTOR INDEX idx ON tbl (embedding)` (`M=16, efC=64, INT8, AUX_TABLE`, auto 8T build).
- **PostgreSQL 17.12 + pgvector 1.0.0 (Default)**: Default `docker.io/pgvector/pgvector:pg17` (`shared_buffers=128MB`, `maintenance_work_mem=64MB`, `max_parallel_maintenance_workers=2`, `hnsw.ef_search=40`), DDL `CREATE INDEX ... USING hnsw (embedding vector_cosine_ops)` (`m=16, ef_construction=64, FP32`).

| Engine (Pure Default) | Insert (50K) | Index Build | Total Load | **Recall@100** | **NDCG** | Serial P50 / P95 / P99 | QPS (1c / 4c / 8c) | **Max QPS (16c)** | 16c P50 / P99 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **CUBRID 11.5 (Default + `FlatGraphSnapshot`)** | 18.08 s | **28.11 s** | **46.19 s** | **0.9641** | **0.9704** | **2.40 / 2.80 / 2.90 ms** | **423 / 1,475 / 2,418** | **2,946.37 QPS** | **4.48 / 15.41 ms** |
| CUBRID 11.5 (Default, Pre-Snapshot) | 14.52 s | 25.98 s | 40.50 s | 0.9642 | 0.9704 | 3.00 / 3.60 / 3.80 ms | 354 / 1,190 / 2,058 | 2,795.28 QPS | 5.08 / 14.12 ms |
| **PostgreSQL 17.12 + pgvector 1.0.0 (Default)** | **10.58 s** | 67.12 s | 77.70 s | 0.9620 | 0.9686 | 5.50 / 7.10 / 8.30 ms | 179 / 542 / 749 | 773.64 QPS | 19.70 / 39.60 ms |
| **CUBRID (`FlatGraphSnapshot`) vs pgvector** | 0.59× | **2.39× faster** | **1.68× faster** | **+0.0021** | **+0.0018** | **2.29×–2.86× faster** | **2.36×–3.23×** | **3.81× faster** | **4.40× / 2.57× lower** |

- **Why Default CUBRID Leads**: CUBRID's default `INT8` (4× compression) + contiguous CSR `FlatGraphSnapshot` fits the entire 50K × 1536D HNSW graph in **87.0 MiB** (`91.2 MB`, down from `96.4 MB` sharded LRU) inside the default `256 MiB` `vector_cache_size` with zero per-hop mutex/hash lookups and software prefetching (`__builtin_prefetch`), whereas pgvector's default `FP32` graph (~360 MiB) exceeds default `maintenance_work_mem=64MB` and `shared_buffers=128MB`.

#### 5-B. Tuned Head-to-Head (`M=16, efC=100, efS=150, 8T Build`, P0/P1 Optimized vs Pre-Opt & pgvector 1.0.0)
| Engine / Mode | Insert (50K) | Build (8T) | Total Load | **Recall@100** | **NDCG** | Serial P50 / P99 | **Max QPS (16c)** | Optimization Gain (QPS) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **CUBRID 11.5 `FP16` (`F16C`)** *(Optimized)* | 13.27 s | 25.50 s | 38.77 s | **0.9755** | **0.9797** | **3.30 / 4.20 ms** | **2,230.34 QPS** | **+51.8%** (vs 1,469.11) |
| pgvector 1.0.0 `halfvec` *(Tuned 8T/4G)* | 10.09 s | 13.81 s | 23.90 s | 0.9749 | 0.9796 | 3.60 / 4.50 ms | 1,879.48 QPS | *(CUBRID +18.7% faster)* |
| **CUBRID 11.5 `INT8` + `DIRECT_PAGE`** *(Optimized)* | 14.09 s | 28.98 s | 43.07 s | **0.9757** | **0.9799** | 3.60 / 4.60 ms | **2,212.53 QPS** | **+38.3%** (vs 1,599.24) |
| pgvector 1.0.0 `FP32` *(Tuned 8T/4G)* | 8.92 s | 21.53 s | 30.45 s | 0.9763 | 0.9805 | 3.30 / 4.40 ms | 1,517.85 QPS | *(CUBRID +45.8% faster)* |
| **CUBRID 11.5 `BQ1` (32×)** *(Optimized)* | 14.18 s | **9.07 s** | **23.25 s** | 0.9597 | 0.9685 | **5.20 / 7.10 ms** | **1,267.29 QPS** | **+249.6% (3.50×)** (vs 362.50) |
| pgvector 1.0.0 `bit+rerank` *(Tuned 8T/4G)* | 9.27 s | 3.43 s | 12.70 s | 0.9789 | 0.9835 | 8.80 / 11.00 ms | 858.25 QPS | *(CUBRID +47.7% faster)* |

#### 5-C. Official `CUBRID/ann-benchmarks` (`nytimes-256-angular` — 290,000 × 256D, COSINE, 10,000 Queries, Top-10, `M=16, efC=200`)
Head-to-head on identical hardware (`GNU 8.5.0`, `RelWithDebInfo`, AVX2, `data_buffer_size=4G`, native `libcascci.so`) against CUBRID's official prototype branch `CUBRID/cubrid` (`cubvec/tta`, `11.5.0.0001-f4f9a0c`, which uses an in-memory block skipping WAL/MVCC persistence):

| Engine | Insert (290K) | Build (`efC=200`) | Total Load | `ef=10` (R / QPS) | `ef=20` (R / QPS) | `ef=40` (R / QPS) | `ef=80` (R / QPS) | `ef=120` (R / QPS) | `ef=200` (R / QPS) | `ef=400` (R / QPS) | `ef=800` (R / QPS) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **Official `cubvec/tta` (`FP32`, in-mem prototype)** | 60.20 s | 195.20 s | 255.40 s | 0.5988 / 3,445 | 0.7234 / 2,953 | 0.8151 / 2,796 | 0.8684 / 2,132 | 0.8937 / 1,652 | 0.9159 / 1,194 | 0.9424 / 729 | 0.9652 / 397 |
| Phase 4 `INT8` *(Pre-Snapshot)* | 14.82 s | 103.69 s | 118.50 s | — | 0.8009 / 1,427 | 0.8433 / 1,151 | 0.8881 / 734 | 0.9070 / 563 | 0.9268 / 380 | 0.9510 / 206 | 0.9718 / 106 |
| **Phase 4 `INT8` + `FlatGraphSnapshot` (WAL/MVCC)** | **14.69 s** | 101.93 s | 116.62 s | **0.6713 / 3,871** | **0.7753 / 3,092** | **0.8450 / 2,432** | **0.8884 / 1,772** | **0.9078 / 1,312** | **0.9269 / 999** | **0.9511 / 545** | **0.9723 / 295** |
| **Phase 4 `FP16` + `FlatGraphSnapshot` (WAL/MVCC)** | **14.54 s** | **99.19 s** | **113.72 s** | 0.6590 / 3,445 | 0.7704 / 2,804 | 0.8434 / 2,128 | 0.8886 / 1,431 | 0.9086 / 1,177 | 0.9281 / 808 | 0.9520 / 448 | 0.9723 / 242 |
| **`FlatGraphSnapshot` Gain (`INT8` After vs Before)** | — | — | **2.19× vs tta** | *(beats tta R+QPS)* | **2.17× QPS** | **2.11× QPS** | **2.41× QPS** | **2.33× QPS** | **2.63× QPS** | **2.65× QPS** | **2.78× QPS** |

- **Pareto Summary**: `FlatGraphSnapshot` delivers **2.11×–2.78×** higher single-client QPS across the entire `ef_search` sweep with zero WAL/MVCC compromise. At matched Recall@10 (e.g., `~0.67`–`0.78`, `~0.845`, `~0.888`–`0.908`, `~0.951`), durable Phase 4 `INT8 + FlatGraphSnapshot` **matches or beats** the non-WAL `cubvec/tta` prototype on the Recall-vs-QPS Pareto frontier while loading **2.19×–2.25× faster** (`113.7–116.6 s` vs `255.4 s`).

### 6. WP-09 Reliability & Concurrency Gates
- **Multi-Session MVCC Isolation & `SAVEPOINT` Rollback** (`OptDebug`): PASS (RYOW via `TxVectorDelta`, concurrent reader sees 0 uncommitted rows, `ROLLBACK TO SAVEPOINT` & full `ROLLBACK` leave 0 ghost nodes).
- **Hard `SIGKILL` (`kill -9`) Crash Recovery** (`OptDebug` `cub_server`): PASS (committed row `8001` survived & indexed by `S_VECTOR_SCAN`; uncommitted row `8002` cleanly rolled back by WAL recovery).
- **`unloaddb` / `loaddb` Round-Trip (`8D` + `1536D` OOS)**: PASS (100% row/norm/dim fidelity + post-reload `CREATE VECTOR INDEX` & `S_VECTOR_SCAN`).
- **64-Thread Core Concurrency Stress** (48 readers + 12 writers + 4 HA epoch invalidators, 512 KB cache budget, 1.68M LRU evictions): PASS in 723.8 ms (**0 deadlocks, 0 errors**).
- **16-Connection Live CS_MODE / JDBC Read+Write Stress** (`RelWithDebInfo`, 360 filtered queries + 60 concurrent DML txns): PASS in 438.9 ms (**0 deadlocks, 0 errors**).

---

## 6. Post-Audit Short-Term Optimization Results (OPT-1 ~ OPT-4)

Applied 4 architecture-safe short-term optimizations (`OPT-1` AVX2 `VPMADDUBSW` `u7×i8` / exact `i8×i8` + precomputed norm/sum metadata; `OPT-2` 4-way batched SIMD + lookahead prefetch in `FlatGraphSnapshot` L0 search & `bulk_build_encoded`; `OPT-3` deferred PK/UNIQUE B+Tree bottom-up bulk load for `CREATE VECTOR INDEX`; `OPT-4` bounded Top-K `rec_bytes` buffer reuse, tighter `INT8` oversample, and lock-free `fast_readers` non-rebuild fast path):

### 6.1 `ann-benchmarks` (`nytimes-256-angular`, 290,000 × 256D, M=16, efC=200, k=10, 4GB buffer, same machine)

| Engine / Quantization | Insert | Index Build | Total Load | QPS @ R≈0.90 (P50) | QPS @ R≈0.942 (P50) | QPS @ R≈0.963 (P50) |
|---|---:|---:|---:|---:|---:|---:|
| **CUBRID 11.5 INT8 (Before OPT-1~4)** | 13.90 s | 101.67 s | 115.57 s | 1,281.7 (0.785 ms) | 567.2 (1.839 ms) | 267.4 (3.541 ms) |
| **CUBRID 11.5 INT8 (After OPT-1~4)** | **13.40 s** | **42.74 s (-58.0%)** | **56.14 s (-51.4%)** | **1,799.8 (+40.4%)** (0.546 ms) | **773.8 (+36.4%)** (1.324 ms) | **421.7 (+57.7%)** (2.448 ms) |
| **CUBRID 11.5 FP16 (Before OPT-1~4)** | 32.08 s | 119.37 s | 151.46 s | 1,119.5 (0.905 ms) | 440.4 (2.393 ms) | 237.1 (4.498 ms) |
| **CUBRID 11.5 FP16 (After OPT-1~4)** | **13.30 s** | **69.76 s (-41.6%)** | **83.07 s (-45.2%)** | **1,661.1 (+48.4%)** (0.600 ms) | **687.6 (+56.1%)** (1.488 ms) | **363.8 (+53.4%)** (2.866 ms) |
| Official CUBRID `cubvec/tta` (FP32, 11.4) | 60.20 s | 195.20 s | 255.40 s | 1,652.0 (0.598 ms) | 729.5 (1.407 ms) | 396.8 (2.620 ms) |
| PostgreSQL 17 + `pgvector 1.0 halfvec` (FP16) | 22.59 s | 63.20 s | 85.80 s | 765.8 (1.306 ms) | 308.0~173.5 | 84.4 (12.646 ms) |
| PostgreSQL 17 + `pgvector 1.0 vector` (FP32) | 22.36 s | 88.94 s | 111.30 s | 638.7 (1.570 ms) | 251.5~154.7 | 72.9 (14.629 ms) |

### 6.2 `VectorDBBench` (`Performance1536D50K`, 50,000 × 1536D OpenAI, k=100, Pure Defaults)

| Engine | Total Load (Insert + Build) | Peak QPS (c=16) | c=1 / 4 / 8 / 16 QPS | Serial P50 / P95 / P99 | Recall@100 / NDCG |
|---|---:|---:|---:|---:|---:|
| **CUBRID 11.5 (Before OPT-1~4)** | 53.52 s | 3,301.1 QPS | 428 / 1,510 / 2,465 / 3,301 | 2.30 / 2.60 / 2.70 ms | 0.9644 / 0.9707 |
| **CUBRID 11.5 (After OPT-1~4)** | **24.71 s (-53.8%)** *(14.27s + 10.44s)* | **3,879.0 QPS (+17.5%)** | **598 / 1,969 / 3,066 / 3,879** | **1.60 / 1.80 / 2.30 ms** | **0.9595 / 0.9667** |
| PostgreSQL 17.12 + `pgvector 1.0.0` (Defaults) | 77.70 s | 773.6 QPS | 179 / 542 / 749 / 774 | 5.50 / 7.10 / 8.30 ms | 0.9620 / 0.9686 |

---

## 7. Phase 5-A Online DML & Auto-Snapshot Recovery Results (`5A-1` ~ `5A-4`)

Applied `5A-1` automatic `FlatGraphSnapshot` rebuild on `REBUILD CONCURRENTLY` commit and lazy single-flight cold-restart warm-up, `TxVectorDelta::publish_to_cache()` `version_epoch` fix, `5A-2` `FlatGraphSnapshot` + 4-way SIMD + TLS-visited `insert_node()`, `5A-3` `upsert_nodes_batch()` + lazy reverse-edge pruning (`max_m + 4`), and `5A-4` dynamic `vector_dml_ef_construction` (default `48`):

| Workload (`INT8`, `M=16, efC=64, efS=40`) | Before Phase 5-A | **After Phase 5-A** | Gain |
|---|---:|---:|---:|
| **256D (50K) Changed Vec `UPDATE` P50** (index delta) | `5.92 ms` (`+3.32 ms`) / 144 TPS | **`3.32 ms` (`+0.51 ms`) / 273.7 TPS** | **6.5× less index overhead (+90% TPS)** |
| **256D (50K) Single `INSERT` P50** (index delta) | `5.53 ms` (`+2.82 ms`) / 168 TPS | **`3.28 ms` (`+0.61 ms`) / 285.0 TPS** | **4.6× less index overhead (+70% TPS)** |
| **256D (50K) Search `POST_DML_DIRTY` (600 DMLs)** | `0.730 ms` P50 (1,353 QPS) | **`0.319 ms` P50** (1,781 QPS avg) | **2.29× lower P50 latency** |
| **256D (50K) Search `POST_REBUILD CONCURRENTLY`** | `0.699 ms` P50 (879 QPS) | **`0.218 ms` P50 (4,474.4 QPS)** | **5.09× QPS restored** |
| **256D (50K) Cold Restart → Lazy Warm-up + Search** | No snapshot (~879 QPS) | **`58.1 ms` warm-up → `0.270 ms` (3,659.0 QPS)** | **4.16× QPS auto-restored** |
| **1536D OOS (10K) Changed Vec `UPDATE` P50** (index delta) | `11.22 ms` (`+8.54 ms`) / 81 TPS | **`4.43 ms` (`+1.63 ms`) / 195.4 TPS** | **5.2× less index overhead (2.41× TPS)** |
| **1536D OOS (10K) Single `INSERT` P50** (index delta) | `11.08 ms` (`+8.42 ms`) / 84 TPS | **`4.54 ms` (`+1.87 ms`) / 184.1 TPS** | **4.5× less index overhead (2.19× TPS)** |
| **1536D OOS (10K) Search `POST_REBUILD CONCURRENTLY`** | `1.002 ms` P50 (875 QPS) | **`0.384 ms` P50 (2,568.9 QPS)** | **2.94× QPS restored** |
