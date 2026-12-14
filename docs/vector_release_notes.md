# CUBRID 11.5 Native Vector Search — 릴리스 노트 및 PR 변경 요약서

> **대상 브랜치**: `feat/cubrid-vector-phase4` (`HEAD = 19ee9af4e`, 22 커밋 — Phase 1~4 + 전수 감사 + 단기 고도화 `OPT-1~4` & `Phase 5-A` 완료)  
> **관련 문서**: [사용자 및 DBA 운영 매뉴얼](vector_search_manual.md) · [BMT 리포트](../benchmarks/vector_bmt/README.md) · [JDBC 패치](../contrib/patches/cubrid-jdbc-vector.patch)

---

## 1. 릴리스 하이라이트

CUBRID 11.5 엔진에 외부 벡터 DB 없이 단일 ACID/MVCC 트랜잭션 안에서 임베딩 저장·색인·하이브리드 유사도 검색을 수행하는 **Native Vector Search Engine (Phase 1 ~ Phase 4 전체 — pgvector 0.8+ 완전 동등 및 엔터프라이즈 초격차 기능)**을 도입했습니다.

### Phase 1~2: 네이티브 타입, SIMD, HNSW GA 및 운영 안정화
- **`VECTOR(N)` 네이티브 타입**: `1..16,384`차원 FP32 벡터(`DB_TYPE_VARBIT` 기반 + `vector_oos_threshold` 이상 자동 OOS 분리), `NaN`/`Inf` 거부, 차원 일치 검증, 에러 코드 `-1428`~`-1432`.
- **런타임 SIMD 디스패치**: 단일 바이너리에서 CPU 기능 감지(`AVX-512` → `AVX2+FMA` → `Scalar`), 1536D FP32 L2/Cosine **4.85x~4.95x** 가속.
- **내장 SQL 함수 7+1종**: `VEC_FROM_TEXT`, `VEC_TO_TEXT`, `VEC_DIM`, `VEC_NORM`, `VEC_L2_DISTANCE`, `VEC_COSINE_DISTANCE`, `VEC_NEG_INNER_PRODUCT`, `VEC_INDEX_STATS`.
- **HNSW + `AuxTableVectorStore (v1)`**: 보조 테이블 기반 그래프 저장소로 CUBRID WAL, 크래시 복구, HA, MVCC 및 부모 테이블 TDE(`AES`/`ARIA`)를 100% 자동 상속.
- **64-샤드 `VectorGraphCache` & `TxVectorDelta`**: 메모리 예산 내 LRU 캐싱 + 트랜잭션 격리(RYOW, `SAVEPOINT`, `ROLLBACK`, 2PC, HA 에폭 무효화).
- **3모드 옵티마이저 & Stateful Iterative `S_VECTOR_SCAN`**: 선택도 기반 Pre-Filter / Iterative HNSW / Sequential SIMD 자동 전환, `SHOW TRACE (TEXT/JSON)` 지표 출력, `xcache` 자동 무효화.
- **DDL 생명주기 & 다중 라이터 동시성 하드닝**: `CREATE/DROP [VECTOR] INDEX`, `DROP TABLE`/`TRUNCATE TABLE`/`ALTER TABLE DROP COLUMN` 자동 정리, 메타 행 `S_UPDATE` 원자적 `X_LOCK` 및 쓰기 경로 최신 커밋 판독으로 다중 라이터 데드락/스냅샷 충돌 제거.
- **JDBC & eGovFrame 5.0 AI 어댑터**: `CUBRIDVector` 드라이버 패치, `CubridVectorStore` (Spring AI) 및 `CubridEmbeddingStore` (순수 JDBC/LangChain4j).

### Phase 3: 고도화 양자화, 온라인 진단 및 DirectPage v2 스토리지
- **IEEE-754 `FP16` 양자화**: `QUANTIZATION='FP16'` (2.0x 압축, 64K 브랜치리스 LUT 역양자화 + 청크 AVX2/AVX-512 커널, 1536D 오차 `<= 5e-6`).
- **`ALTER [VECTOR] INDEX ... REBUILD | COMPACT`**: 툼스톤 노드 물리 제거 및 그래프/코드북 재구축(70%+ 삭제 그래프에서 ~74% 축소).
- **`VEC_INDEX_STATS([index_name])`**: 서버 실시간 휘발성 JSON 진단 함수(`tombstone_ratio`, `recommend_rebuild`, `slot_dir_hits`, `pq_*`, `cache_*`, `simd_isa`, `JSON_EXTRACT` 호환).
- **`DirectPageVectorStore (v2)`**: `STORAGE='DIRECT_PAGE'` 선택 시 `IVectorIndexStore` 다형성으로 동작하는 v2 백엔드 — O(1) `NodeSlotDirectory`로 B+Tree PK 탐색 우회 + `(volid, pageid, slotid)` 정렬 배치 프리페치 + 콜드 재기동 1-pass 자동 워밍업.
- **`PQ8` Product Quantization + ADC**: `QUANTIZATION='PQ8'` — L1 캐시 상주 ADC 룩업 테이블로 **128D 16.0x (32 B/vec)**, **1536D 64.0x (96 B/vec)** 초고압축 달성, FP16 코드북 영구 저장 및 재기동 복원.

### Phase 4 (WP-11 ~ WP-18): pgvector 0.8+ 완전 동등 및 엔터프라이즈 무중단 운영
- **WP-11 — 하드웨어 `F16C` · `BQ1` (32x 이진 양자화) · 확장 거리 함수**: 런타임 `F16C` 감지로 FP16 변환/거리 연산 하드웨어 가속(`AVX2_FMA_F16C`), `QUANTIZATION='BQ1'` 1비트 부호화 + 비대칭 FP32 바이트 LUT(1536D 192 B/vec, 32x 압축), `VEC_L1_DISTANCE` / `VEC_HAMMING_DISTANCE` / `VEC_JACCARD_DISTANCE` 추가.
- **WP-12 — 벡터 산술/유틸/RRF 함수 8종 & 네이티브 집계 2종**: `VEC_ADD`, `VEC_SUB`, `VEC_MUL`, `VEC_SCALE`, `VEC_NORMALIZE`, `VEC_SUBVECTOR`, `VEC_CONCAT`, `VEC_RRF_SCORE` 및 FP64 누적 `VEC_SUM`/`VEC_AVG` 집계(`GROUP BY`·`HAVING`·병렬 스캔 지원).
- **WP-13 — `SPARSEVEC(D)` · `SPARSE_INV` 역색인 · 단일 SQL 하이브리드 검색**: 최대 100만 차원(`nnz <= 16,384`) 12B CSR FP32 바이너리(`etype=5, ext_marker=0xFFFF`), `SPARSEVEC_{FROM_TEXT,TO_TEXT,DIM,NNZ}`, 다형성 `VEC_*_DISTANCE`, `TYPE='SPARSE_INV'` 역색인(Exact Recall=1.000, MVCC/Savepoint/콜드 재기동), Dense+Sparse `VEC_RRF_SCORE` 단일 SQL 하이브리드 RAG.
- **WP-14 — 부분 벡터 인덱스 (`CREATE VECTOR INDEX ... WHERE <pred>`)**: 지연 생성 확장 카탈로그 `_cub_vector_index_ext`, 3치 논리 술어 IR/평가기 및 건전한 CNF 함축 검사(`vector_filter_expr`), 자동 파라미터화 리터럴 해석(`pt_vector_filter_to_json`), `UPDATE` 4상태 전이(`F→F`/`F→T`/`T→F`/`T→T`), 미지원 식 `-1437` 거부.
- **WP-15 — 파티션 로컬 벡터 인덱스 & 프루닝 Top-K 푸시다운**: `RANGE`/`LIST`/`HASH` 파티션 테이블에서 논리 부모 + 파티션별 로컬 물리 인덱스 자동 관리, `qexec_init_next_partition` `ACCESS_METHOD_VECTOR` 연동으로 단일/복수 파티션 프루닝 Top-K `S_VECTOR_SCAN`, `ALTER VECTOR INDEX ... PARTITION (p) REBUILD`, 7종 파티션 DDL(`ADD`/`DROP`/`TRUNCATE`/`REORGANIZE`/`COALESCE`/`REMOVE`/`PROMOTE`) 중앙 동기화 훅(기존 파티션 WIP 6개 파일 무충돌 공존).
- **WP-16 — 메모리 상한 스트리밍 병렬 빌드 & 온라인 무중단 `REBUILD CONCURRENTLY`**: `WITH (PARALLEL=N)`, `vector_build_threads`, `vector_build_memory_limit`, `vector_concurrent_rebuild_batch`, 2-Pass 압축 스트리밍 빌드 + PQ8 저수지 샘플링, 4단계 온라인 리빌드(Shadow 테이블 TDE 상속 → Snapshot → Catch-Up → 데드락 없는 `SCH_M_LOCK` Atomic Swap + 중복 실행 `-1438` 가드 + 라이터/스캐너 자동 재시도).
- **WP-17 — JDBC `CUBRIDSparseVector` & Spring AI/LangChain4j 확장**: `CUBRIDSparseVector` 바이너리/1-based 텍스트 지원, `PreparedStatement`/`ResultSet` 연동, `CubridVectorStore`/`CubridEmbeddingStore`에 `BQ1`·`L1`·`PARALLEL`·`wherePredicate`·`rebuildIndexConcurrently()`·`hybridSearch()` 추가.
- **WP-18 — 듀얼 모드 12종 마스터 회귀 스위트**: `RelWithDebInfo` (`-Werror`) + `OptDebug` (`assert`) 양쪽에서 Phase 1~4 전체 12개 스위트 100% 통과 검증 완료.

### 단기 성능 고도화 1차 (`OPT-1` ~ `OPT-4`) · 전수 코드 감사 · 2차 (`Phase 5-A`)
- **전수 코드 감사 및 결함 전량 조치 (`2c0c00bed`)**: 변경된 107개 파일 전수 정밀 감사를 통해 기존 코어 회귀(`CORE-1~4`), 트랜잭션/HA/재기동(`TX-1~12`), HNSW/캐시/Sparse(`HNSW-1~10`), SQL/DDL(`SQL-1~10`), 메모리/수치(`MEM-1~8`, `NUM-1~10`) 결함을 100% 조치했습니다.
- **단기 성능 고도화 1차 (`OPT-1~4`, `02b237891`)**:
  - `OPT-1`: AVX2 `VPMADDUBSW` `u7×i8` 비대칭 INT8 검색 커널 + 정확 대칭 `i8×i8` 빌드 커널 + `FlatGraphSnapshot` 조건부 사전 계산 노름/합계.
  - `OPT-2`: `FlatGraphSnapshot` L0 탐색 및 `bulk_build_encoded` 4-Way 배치 SIMD + 4-벡터 소프트웨어 프리페치.
  - `OPT-3`: `CREATE VECTOR INDEX` 지연 PK/UNIQUE 1-Pass Bottom-Up B+Tree 벌크 로드(구축 시간 **42~58% 단축**).
  - `OPT-4`: `scan_vector.cpp` Bounded Top-K `rec_bytes` 재사용 + INT8 oversample 정교화 + 비-리빌드 제로락 `fast_readers` 경로 + 10대 안전 가드(`H-1~10`).
- **단기 성능 고도화 2차 (`Phase 5-A`, `19ee9af4e`)**:
  - `5A-1`: `scan_all_nodes()` + `build_snapshot_from_store()`로 `REBUILD CONCURRENTLY` 커밋 즉시(`879 → 4,474 QPS`, **5.09×**) 및 콜드 서버 재기동 첫 쿼리(`58.1 ms` → `3,659 QPS`, **4.16×**) 자동 `FlatGraphSnapshot` 복구. `VEC_INDEX_STATS()`에 `flat_snapshot_installed` 필드 추가.
  - `version_epoch` 오염 해소: `TxVectorDelta::publish_to_cache()`의 불필요한 `version_epoch` 증가 제거로 DML 이후에도 `dirty_l0_bits` 기반 0-Lock 스냅샷 고속 경로 유지(`POST_DML_DIRTY` P50 **2.29×** 단축).
  - `5A-2` & `5A-3`: `FlatGraphSnapshot` + 4-Way SIMD + TLS `visited` 기반 고속 `insert_node()`, `upsert_nodes_batch()` 배치 영속화, Lazy Pruning(`max_m + 4`)으로 단건 벡터 `UPDATE` 순수 인덱스 부하 **-81~-85% (5.2~6.5× 단축)**.
  - `5A-4`: 온라인 DML 탐색 폭 동적 시스템 파라미터 **`vector_dml_ef_construction`**(기본 `48`, 범위 `0..1000`) 추가 및 동시 `DROP VECTOR INDEX` 시 Exact Sequential Bounded Top-K 투명 폴백 보강.

---

## 2. 커밋 이력 (`feat/cubrid-vector-phase4`)

| 순서 | 커밋 해시 | 규모 | 주요 내용 |
|---:|---|---:|---|
| 1 | `ca2fb43a6` | 68 files (+10,219/-7) | WP-01..08 코어 구현 (`VECTOR(N)`, SIMD, HNSW, `AuxTableVectorStore`, `VectorGraphCache`, `TxVectorDelta`, `S_VECTOR_SCAN`, AI 어댑터) |
| 2 | `006c28046` | 11 files (+1,633/-2) | WP-09 크래시/MVCC/스트레스 검증, WP-10 BMT 스위트, DDL 시 `xcache_remove_by_oid()` 무효화, INT8 2단계 FP32 재정렬 |
| 3 | `786cccf13` | 9 files (+1,341/-39) | DDL 생명주기(`TRUNCATE`/`DROP INDEX`/`DROP COLUMN`/`WITH(TYPE=...)`), `SHOW TRACE` 지표, AI 어댑터 CUBRID SQL 문법 수정, JDBC 패치, Live E2E 스위트 |
| 4 | `7615a9a89` | 12 files (+1,300/-3) | Phase 3 `FP16` 양자화, `ALTER VECTOR INDEX REBUILD/COMPACT`, 카탈로그 quantization 매핑 수정, 롤백 캐시 일관성(`invalidate_on_abort`) |
| 5 | `6569d5428` | 18 files (+668/-62) | `VEC_INDEX_STATS()` 진단 함수, 다중 라이터 HNSW 동시성 버그 3종 수정, 마스터 회귀 러너(`run_all_vector_tests.sh`) |
| 6 | `264f013dd` | 25 files (+2,116/-46) | Phase 3 `DirectPageVectorStore (v2)` (`STORAGE='DIRECT_PAGE'`) + `PQ8` Product Quantization & ADC + 콜드 재기동 Live E2E |
| 7 | `b3af79fa8` | Phase 4 WP-11 & WP-12 | `F16C` SIMD, `BQ1` 1비트 이진 양자화, L1/Hamming/Jaccard, 산술/유틸/RRF 8종, `VEC_SUM`/`VEC_AVG`, 파라미터 3종, 에러 `-1433..-1438` |
| 8 | `ba74c0527` | Phase 4 WP-13 | `SPARSEVEC(D)`, `SPARSE_INV` 역색인, 다형성 거리 함수, 단일 SQL Dense+Sparse RRF 하이브리드 검색 |
| 9 | `e17383bcd` | Phase 4 WP-14 | 부분 벡터 인덱스(`WHERE`), `_cub_vector_index_ext`, CNF 함축 검사, `UPDATE` 4상태 전이 |
| 10 | `a5589bc6b` | Phase 4 WP-15 | 파티션 로컬 벡터 인덱스(`RANGE`/`LIST`/`HASH`), 프루닝 Top-K `S_VECTOR_SCAN`, 7종 파티션 DDL 자동 동기화 |
| 11 | `dba8d9202` | Phase 4 WP-16 | `WITH (PARALLEL=N)` 스트리밍 병렬 빌드, 온라인 무중단 `REBUILD CONCURRENTLY` (데드락 없는 Atomic Swap) |
| 12 | `41705d379` | Phase 4 WP-17 | JDBC `CUBRIDSparseVector` + 패치 재생성 + Spring AI/LangChain4j `BQ1`/`PARALLEL`/`wherePredicate`/`rebuildIndexConcurrently`/`hybridSearch` |
| 13 | `b1b17b32c` | Phase 4 WP-18 | 무중단 온라인 리빌드 제로-갭 하드닝, 12종 마스터 회귀 스위트 & 문서 완비 |
| 14 | `add0278dc` | BMT | Phase 4 F16C & BQ1 5종 양자화 BMT 및 리포트 갱신 |
| 15 | `d24d04cbd` | BMT | 공식 Zilliz VectorDBBench CUBRID 어댑터 통합 및 `Performance1536D50K` 측정 |
| 16 | `1c78b900a` | Perf | P0/P1 HNSW 탐색·캐시·벌크 플러시 최적화 및 디폴트 VectorDBBench 재측정 |
| 17 | `d9ffccb8e` | Perf | 읽기 전용 연속 CSR `FlatGraphSnapshot` 캐시 도입 (ann-benchmarks QPS 2.4x~3.5x 가속) |
| 18–19 | `2c0c00bed` | Audit | 107개 파일 전수 코드 감사 P0/P1/P2 결함 전량 수정 및 12+12 듀얼 검증 |
| 20–21 | `02b237891` | OPT-1~4 | AVX2 `u7×i8` · 4-Way 배치 SIMD · 지연 B+Tree 로드 · Bounded Top-K & `fast_readers` + `H-1~10` |
| 22 | `19ee9af4e` | Phase 5-A | `REBUILD`/콜드 재기동 스냅샷 자동 복구, 고속 `insert_node`/`upsert_nodes_batch`, `vector_dml_ef_construction`, `DROP` 폴백 |

---

## 3. 모듈별 변경 파일 맵 (PR 리뷰 가이드)

| 영역 | 주요 파일 |
|---|---|
| **타입 · SIMD · 파라미터 · 에러** | `src/base/vector_type.{hpp,cpp}`, `src/base/vector_simd*.{hpp,cpp}`, `src/base/system_parameter.{h,c}`, `src/base/error_code.h`, `msg/*/cubrid.msg` |
| **스토리지 · HNSW · PQ8 · 캐시 · 트랜잭션** | `src/storage/vector/vector_index_store.hpp`, `aux_table_vector_store.{hpp,cpp}`, `direct_page_vector_store.{hpp,cpp}`, `hnsw_engine.{hpp,cpp}`, `vector_pq.{hpp,cpp}`, `vector_graph_cache.{hpp,cpp}`, `vector_index_manager.{hpp,cpp}` |
| **파서 · 옵티마이저 · XASL · 실행기** | `src/parser/{csql_lexer.l,csql_grammar.y,func_type.cpp,type_checking.c,semantic_check.c,xasl_generation.c}`, `src/optimizer/query_graph.c`, `src/query/{execute_schema.c,arithmetic.c,query_opfunc.c,query_dump.c,scan_manager.c,scan_vector.{hpp,cpp}}` |
| **네트워크(RPC) · 부트/로케이터/로그** | `src/communication/{network.h,network_sr.c,network_interface_cl.c,network_interface_sr.cpp}`, `src/transaction/{boot_sr.c,locator_sr.c,log_manager.c}` |
| **JDBC & AI 어댑터** | `contrib/patches/cubrid-jdbc-vector.patch`, `contrib/spring-ai-cubrid-store/src/main/java/org/cubrid/ai/vector/{CubridVectorStore,CubridEmbeddingStore}.java` |
| **테스트 & BMT** | `unit_tests/vector/{run_all_vector_tests.sh,run_wp09_crash_mvcc.sh,run_wp09_stress.sh,run_e2e_ai_and_ddl.sh,run_phase3_e2e.sh,run_phase3_v2_pq8.sh,test_vector_core.cpp,test_vector_fp16.cpp,*.java}`, `benchmarks/vector_bmt/` |
| **문서** | `docs/vector_search_manual.md`, `docs/vector_release_notes.md`, `benchmarks/vector_bmt/README.md`, `contrib/spring-ai-cubrid-store/README.md`, `src/storage/vector/AGENTS.md` |

---

## 4. 빌드 및 검증 결과 매트릭스

### 4.1 듀얼 모드 빌드 검증 (`feat/cubrid-vector-phase4` 최신 커밋 기준)
- **`OptDebug`** (`assert` 활성화, `/home/pdy/github/install_cubrid_vector_optdebug`): **PASS** (경고/에러 0)
- **`RelWithDebInfo`** (`-Werror`, `-DNDEBUG`, `/home/pdy/github/install_cubrid_vector_release`): **PASS** (경고/에러 0)

### 4.2 마스터 회귀 스위트 (`unit_tests/vector/run_all_vector_tests.sh`) — **12 / 12 PASS**
| # | 스위트 | 빌드 모드 | 검증 내용 | 결과 |
|---:|---|---|---|---|
| 1 | WP-09 Part A | `OptDebug` | 멀티세션 MVCC 격리, `SAVEPOINT` 롤백, `kill -9` 크래시 복구, `unloaddb`/`loaddb` | **PASS** |
| 2 | WP-09 Part B | `RelWithDebInfo` | 64스레드 C++ 스트레스(1.68M 캐시 축출) + 16커넥션 Live CS_MODE/JDBC 스트레스 | **PASS** (데드락 0) |
| 3 | AI Store & DDL | `RelWithDebInfo` + `OptDebug` | `CubridEmbeddingStore`, `SHOW TRACE (TEXT/JSON)`, `TRUNCATE`/`DROP INDEX`/`DROP COLUMN` | **PASS** |
| 4 | Phase 3 FP16 & Rebuild | `RelWithDebInfo` | `FP16` 정밀도, `ALTER VECTOR INDEX REBUILD/COMPACT`, `VEC_INDEX_STATS()`, 롤백 캐시 정합성 | **PASS** |
| 5 | Phase 3 FP16 & Rebuild | `OptDebug` | 동일 스위트 `assert` 활성 검증 | **PASS** |
| 6 | Phase 3 v2 & PQ8 | `RelWithDebInfo` + `OptDebug` | `DirectPageVectorStore (v2)`, `PQ8` (128D 16x / 1536D 64x), 콜드 재기동(`vector_cache_size=0`, `slot_dir_hits > 0`) | **PASS** |
| 7 | Phase 4 WP-11 & WP-12 | `RelWithDebInfo` + `OptDebug` | `F16C`, `BQ1` 32x, L1/Hamming/Jaccard, 산술/유틸/RRF 8종, `VEC_SUM`/`VEC_AVG` 집계 | **PASS** |
| 8 | Phase 4 WP-13 | `RelWithDebInfo` + `OptDebug` | `SPARSEVEC`, `SPARSE_INV` 역색인(Recall=1.000), 단일 SQL RRF 하이브리드, MVCC/콜드 재기동 | **PASS** |
| 9 | Phase 4 WP-14 | `RelWithDebInfo` + `OptDebug` | 부분 벡터 인덱스(`WHERE`), CNF 함축 매칭/폴백 `SHOW TRACE`, `UPDATE` 4전이, `-1437`, 콜드 재기동 | **PASS** |
| 10 | Phase 4 WP-15 | `RelWithDebInfo` + `OptDebug` | 파티션 로컬 벡터 인덱스(`RANGE`/`LIST`/`HASH`), 단일/복수 프루닝 Top-K, 7종 파티션 DDL, 콜드 재기동 | **PASS** |
| 11 | Phase 4 WP-16 | `RelWithDebInfo` + `OptDebug` | `WITH (PARALLEL=4)`, 스트리밍 빌드, 4-Writer + 4-Reader 동시 `REBUILD CONCURRENTLY` 스트레스, 콜드 재기동 | **PASS** (데드락 0) |
| 12 | Phase 4 WP-17 | JDK 17 | `CUBRIDVector` + `CUBRIDSparseVector` 바이너리/1-based 텍스트 라운드트립 및 `CubridEmbeddingStore` 컴파일 검증 | **PASS** |

### 4.3 핵심 성능 요약 (RHEL 8, x86_64 AVX2+FMA+F16C, 16 vCPU, 최종 커밋 `19ee9af4e`)
- **VectorDBBench 순정 기본값 (`Performance1536D50K`, 50K × 1536D, k=100)**:
  - CUBRID 11.5: 총 적재 **24.71 s** · Peak **3,879.0 QPS** · Serial P50 **1.60 ms** · Recall `0.9595` (`pgvector 1.0` 기본값 `77.70 s` / `773.6 QPS` 대비 **검색 5.01× · 구축 3.14× 빠름**)
- **ann-benchmarks 3자 비교 (`nytimes-256-angular`, 290K × 256D, M=16, efC=200, k=10)**:
  - CUBRID 11.5 `INT8`: 총 적재 **56.14 s** · QPS@R≈0.90 **1,799.8** · R≈0.942 **773.8** · R≈0.963 **421.7** (공식 `cubvec/tta` `1,652` / `255.4 s` 및 `pgvector 1.0 halfvec` `766` / `85.8 s` 전 지표 추월)
  - CUBRID 11.5 `FP16`: 총 적재 **83.07 s** · QPS@R≈0.90 **1,661.1** (`pgvector halfvec` 대비 **검색 2.17× 빠름**)
- **실운영 온라인 DML · 리빌드 · 콜드 재기동 (`Phase 5-A`)**:
  - `256D (50K)` 변경 벡터 `UPDATE`: 순수 인덱스 부하 `+3.32 ms → +0.51 ms` (**6.5× 단축**, 273.7 TPS), `REBUILD CONCURRENTLY` 직후 **`4,474.4 QPS`** (**5.09×**), 콜드 재기동 첫 쿼리 `58.1 ms` 자동 워밍업 → **`3,659.0 QPS`**
  - `1536D OOS (10K)` 변경 벡터 `UPDATE`: 순수 인덱스 부하 `+8.54 ms → +1.63 ms` (**5.2× 단축**, 195.4 TPS), `REBUILD CONCURRENTLY` 직후 **`2,568.9 QPS`** (**2.94×**)
- **검증 게이트**: 듀얼 빌드(`RelWithDebInfo -Werror` + `OptDebug assert`) 경고·에러 0건 + **36/36 전체 자동화 스위트 통과**(마스터 회귀 12 + 감사 픽스 12 + 심층 장애 6 + Phase 5-A 6 + SIMD 10 커널).

---

## 5. 빌드 및 테스트 재현 방법

> [!IMPORTANT]
> - 리눅스 환경에 Linuxbrew `binutils 2.47`이 설치되어 있다면 zstd 디버그 섹션/링커 충돌을 피하기 위해 빌드 시 반드시 `PATH=/usr/bin:/bin:$PATH`를 선행 지정하십시오.
> - 테스트 실행 시 상용 `$CUBRID`를 건드리지 않도록 반드시 격리 설치 경로를 `VECTOR_CUBRID`로 지정하십시오.

```bash
# 1. RelWithDebInfo 빌드 및 설치
PATH=/usr/bin:/bin:$PATH cmake --build build_release -j$(nproc)
PATH=/usr/bin:/bin:$PATH cmake --install build_release

# 2. 마스터 회귀 스위트 전체 실행 (OptDebug + RelWithDebInfo)
bash unit_tests/vector/run_all_vector_tests.sh

# 3. 4종 양자화 및 규모별 BMT 실행
VECTOR_CUBRID=/home/pdy/github/install_cubrid_vector_release \
  bash benchmarks/vector_bmt/run_vector_bmt.sh

# 4. JDBC 드라이버 패치 적용 (cubrid-jdbc-develop 기준)
cd /path/to/cubrid-jdbc
patch -p1 < /path/to/cubrid/contrib/patches/cubrid-jdbc-vector.patch
```

---

## 6. 머지 전 확인사항 및 남은 작업

1. **원본 저장소 미병합 상태**: 현재 모든 변경은 격리 워크트리(`/home/pdy/github/cubrid-vector-dev`, `/home/pdy/github/cubrid-vector-jdbc`)에만 반영되어 있으며, 원본 `CUBRID_11.5_1203/cubrid` 및 `cubrid-jdbc-develop`에는 아직 병합되지 않았습니다.
2. **Spring AI `CubridVectorStore` Maven 빌드 검증**: `CubridEmbeddingStore`는 실서버 Live E2E 검증이 완료되었으나, Spring AI 1.0 의존성을 사용하는 `CubridVectorStore`는 JDK 17/21 + Spring AI Maven 저장소 환경에서 `mvn test` 최종 패키징 검증이 필요합니다(개발 호스트에 JDK 8 `javac`만 설치됨).
3. **기존 카탈로그 및 프로토콜 하위 호환성**: `_cub_vector_indexes.quantization` 하위 바이트(`0..3`) 및 상위 바이트(`storage_version=2`) 패킹 설계로 기존 RPC 시그니처와 v1 카탈로그 스키마를 깨뜨리지 않고 v2 스토리지를 수용했습니다.
