# CUBRID 11.5 Native Vector Search — 릴리스 노트 및 PR 변경 요약서

> **대상 브랜치**: `feat/cubrid-vector` (기준: `origin/develop` 대비 +6개 구현 커밋, 총 **90개 파일 변경, +17,148 / -30 라인**)  
> **관련 문서**: [사용자 및 DBA 운영 매뉴얼](vector_search_manual.md) · [BMT 리포트](../benchmarks/vector_bmt/README.md) · [JDBC 패치](../contrib/patches/cubrid-jdbc-vector.patch)

---

## 1. 릴리스 하이라이트

CUBRID 11.5 엔진에 외부 벡터 DB 없이 단일 ACID/MVCC 트랜잭션 안에서 임베딩 저장·색인·하이브리드 유사도 검색을 수행하는 **Native Vector Search Engine (Phase 1 ~ Phase 3 전체)**을 도입했습니다.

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

---

## 2. 커밋 이력 (`feat/cubrid-vector`)

| 순서 | 커밋 해시 | 규모 | 주요 내용 |
|---:|---|---:|---|
| 1 | `ca2fb43a6` | 68 files (+10,219/-7) | WP-01..08 코어 구현 (`VECTOR(N)`, SIMD, HNSW, `AuxTableVectorStore`, `VectorGraphCache`, `TxVectorDelta`, `S_VECTOR_SCAN`, AI 어댑터) |
| 2 | `006c28046` | 11 files (+1,633/-2) | WP-09 크래시/MVCC/스트레스 검증, WP-10 BMT 스위트, DDL 시 `xcache_remove_by_oid()` 무효화, INT8 2단계 FP32 재정렬 |
| 3 | `786cccf13` | 9 files (+1,341/-39) | DDL 생명주기(`TRUNCATE`/`DROP INDEX`/`DROP COLUMN`/`WITH(TYPE=...)`), `SHOW TRACE` 지표, AI 어댑터 CUBRID SQL 문법 수정, JDBC 패치, Live E2E 스위트 |
| 4 | `7615a9a89` | 12 files (+1,300/-3) | Phase 3 `FP16` 양자화, `ALTER VECTOR INDEX REBUILD/COMPACT`, 카탈로그 quantization 매핑 수정, 롤백 캐시 일관성(`invalidate_on_abort`) |
| 5 | `6569d5428` | 18 files (+668/-62) | `VEC_INDEX_STATS()` 진단 함수, 다중 라이터 HNSW 동시성 버그 3종 수정, 마스터 회귀 러너(`run_all_vector_tests.sh`) |
| 6 | `264f013dd` | 25 files (+2,116/-46) | Phase 3 `DirectPageVectorStore (v2)` (`STORAGE='DIRECT_PAGE'`) + `PQ8` Product Quantization & ADC + 콜드 재기동 Live E2E |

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

### 4.1 듀얼 모드 빌드 검증 (최종 커밋 `264f013dd` 기준)
- **`OptDebug`** (`assert` 활성화, `/home/pdy/github/install_cubrid_vector_optdebug`): **PASS** (경고/에러 0)
- **`RelWithDebInfo`** (`-Werror`, `-DNDEBUG`, `/home/pdy/github/install_cubrid_vector_release`): **PASS** (경고/에러 0)

### 4.2 마스터 회귀 스위트 (`unit_tests/vector/run_all_vector_tests.sh`) — **6 / 6 PASS**
| # | 스위트 | 빌드 모드 | 검증 내용 | 결과 |
|---:|---|---|---|---|
| 1 | WP-09 Part A | `OptDebug` | 멀티세션 MVCC 격리, `SAVEPOINT` 롤백, `kill -9` 크래시 복구, `unloaddb`/`loaddb` | **PASS** |
| 2 | WP-09 Part B | `RelWithDebInfo` | 64스레드 C++ 스트레스(1.68M 캐시 축출) + 16커넥션 Live CS_MODE/JDBC 스트레스 | **PASS** (데드락 0) |
| 3 | AI Store & DDL | `RelWithDebInfo` + `OptDebug` | `CubridEmbeddingStore`, `SHOW TRACE (TEXT/JSON)`, `TRUNCATE`/`DROP INDEX`/`DROP COLUMN` | **PASS** |
| 4 | Phase 3 FP16 & Rebuild | `RelWithDebInfo` | `FP16` 정밀도, `ALTER VECTOR INDEX REBUILD/COMPACT`, `VEC_INDEX_STATS()`, 롤백 캐시 정합성 | **PASS** |
| 5 | Phase 3 FP16 & Rebuild | `OptDebug` | 동일 스위트 `assert` 활성 검증 | **PASS** |
| 6 | Phase 3 v2 & PQ8 | `RelWithDebInfo` + `OptDebug` | `DirectPageVectorStore (v2)`, `PQ8` (128D 16x / 1536D 64x), 콜드 재기동(`vector_cache_size=0`, `slot_dir_hits > 0`) | **PASS** |

### 4.3 핵심 성능 요약 (RHEL 8, x86_64 AVX2+FMA, 16 vCPU)
- **Live CUBRID 11.5 (`RelWithDebInfo`, CS_MODE/JDBC)**:
  - `5,000 × 128D` Top-10: 순차 SIMD 5.85 ms → `S_VECTOR_SCAN` **0.28 ms (20.58x 가속, Recall@10 = 1.000)**
  - `1,000 × 1536D (OOS)` Top-10: 순차 SIMD 8.27 ms → `S_VECTOR_SCAN` **0.40 ms (20.47x 가속, Recall@10 = 0.990)**
- **4종 양자화 비교 (`10,000 × 128D`, COSINE, `M=16, efS=64`, 1T)**:
  - `FP32`: 1.0x, Recall 0.9980, P50 0.136 ms, 7,366 QPS
  - `FP16`: 2.0x, Recall 0.9980, P50 0.200 ms, 4,857 QPS
  - `INT8`: 4.0x, Recall 1.0000, P50 0.156 ms, 6,415 QPS
  - `PQ8`: **16.0x (1536D 64.0x)**, Recall 0.9740, P50 0.188 ms, 5,354 QPS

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
