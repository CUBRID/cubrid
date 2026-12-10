# CUBRID 11.5 Native Vector Search 사용자 및 DBA 운영 매뉴얼

> **적용 대상**: CUBRID 11.5 Native Vector Search Engine (`feat/cubrid-vector`, Phase 1~3 완료 기준)  
> **관련 문서**: [릴리스 노트 및 변경 요약서](vector_release_notes.md) · [BMT 리포트](../benchmarks/vector_bmt/README.md) · [Spring AI / LangChain4j 어댑터](../contrib/spring-ai-cubrid-store/README.md)

---

## 목차
1. [개요 및 아키텍처](#1-개요-및-아키텍처)
2. [`VECTOR(N)` 데이터 타입](#2-vectorn-데이터-타입)
3. [내장 SQL 함수 레퍼런스 (`VEC_*`)](#3-내장-sql-함수-레퍼런스-vec_)
4. [벡터 인덱스 DDL 및 생명주기](#4-벡터-인덱스-ddl-및-생명주기)
5. [스토리지 백엔드 및 양자화 선택 가이드](#5-스토리지-백엔드-및-양자화-선택-가이드)
6. [하이브리드 검색, 옵티마이저 3모드 및 `SHOW TRACE`](#6-하이브리드-검색-옵티마이저-3모드-및-show-trace)
7. [시스템 파라미터 레퍼런스](#7-시스템-파라미터-레퍼런스)
8. [DBA 운영, 모니터링 및 유지보수 (`VEC_INDEX_STATS`)](#8-dba-운영-모니터링-및-유지보수-vec_index_stats)
9. [에러 코드 레퍼런스](#9-에러-코드-레퍼런스)
10. [JDBC 및 전자정부프레임워크 5.0 (Spring AI / LangChain4j) 연동](#10-jdbc-및-전자정부프레임워크-50-spring-ai--langchain4j-연동)
11. [알려진 제약사항](#11-알려진-제약사항)

---

## 1. 개요 및 아키텍처

CUBRID 11.5 Native Vector Search는 별도의 외부 벡터 데이터베이스(Milvus, Qdrant, pgvector 등)를 띄우지 않고 **단일 CUBRID 엔진 내부에서 관계형 데이터와 고차원 임베딩 벡터를 하나의 ACID 트랜잭션과 MVCC 스냅샷으로 저장·색인·검색**할 수 있는 내장 벡터 검색 엔진입니다.

### 핵심 아키텍처 구성 요소
| 계층 | 구성 요소 | 역할 및 특징 |
|---|---|---|
| **타입/저장** | `VECTOR(N)` (`DB_TYPE_VARBIT` + OOS) | 1~16,384차원 FP32 벡터 저장. 고차원 벡터는 CUBRID OOS(Out-of-Line Storage)로 자동 분리되어 힙 페이지 오염 방지 |
| **연산 가속** | 런타임 SIMD 디스패치 | CPU 기능에 따라 `AVX-512` → `AVX2+FMA` → `Scalar` 자동 선택(단일 바이너리). FP32/FP16/INT8/PQ8 커널 지원 |
| **인덱스 엔진** | HNSW + 4종 양자화 | `FP32` / `FP16` / `INT8`(기본) / `PQ8`(ADC 룩업 테이블) 지원 + 2단계 원문 FP32 정밀 재정렬(Reranking) |
| **스토리지 추상화** | `IVectorIndexStore` (`v1`/`v2`) | **v1 (`AUX_TABLE`)**: 보조 테이블 기반(WAL·HA·MVCC·TDE 100% 자동 상속)<br>**v2 (`DIRECT_PAGE`)**: O(1) `NodeSlotDirectory` + 페이지 정렬 배치 프리페치로 B+Tree 탐색 우회 |
| **메모리 캐시** | 64-샤드 `VectorGraphCache` | `vector_cache_size` 예산 내 LRU 관리, 락 경합 최소화 |
| **트랜잭션 격리** | `TxVectorDelta` | 트랜잭션별 미커밋 INSERT/UPDATE/DELETE 델타 오버레이(RYOW 보장, `SAVEPOINT`·`ROLLBACK`·2PC·HA 에폭 연동) |
| **질의 실행** | 3모드 옵티마이저 & `S_VECTOR_SCAN` | 선택도에 따라 Pre-Filter / Stateful Iterative `S_VECTOR_SCAN` / Sequential SIMD 자동 전환 |
| **보안** | TDE 자동 상속 | 부모 테이블의 `ENCRYPT = AES` / `ARIA` 설정을 내부 보조 테이블(`__cub_vec_*_meta`, `__cub_vec_*_graph`)에 자동 상속 |

---

## 2. `VECTOR(N)` 데이터 타입

### 2.1 선언 문법 및 차원 범위
```sql
CREATE TABLE documents (
    id        INT PRIMARY KEY,
    category  VARCHAR(64),
    content   VARCHAR(4096),
    metadata  JSON,
    embedding VECTOR(1536)
);
```
- **허용 차원 (`N`)**: `1 <= N <= 16384` (범위 위반 시 에러 `-1428`).
- **내부 정밀도 매핑**: `VECTOR(N)`은 `DB_TYPE_VARBIT` 기반 고정 바이너리 형식으로 저장되며, 비트 정밀도는 `(4 + N * 4) * 8` bits입니다.
- **디스크 바이너리 포맷 (Little-Endian)**:
  ```text
  [ flags (1B) | etype (1B, 0=FP32) | dim (2B LE) | float32[0..dim-1] (4*N B LE) ]
  ```
  - `flags`: `0x00` (일반), `0x01` (`VEC_FLAG_NORMALIZED`, 단위 노름 자동 감지)
  - `128D` = 516 bytes, `1024D` = 4,100 bytes, `1536D` = 6,148 bytes.
- **OOS 자동 분리**: `vector_oos_threshold` (기본 `256`차원 = 1,028B) 이상의 고차원 벡터는 OOS 영역으로 자동 저장되어 일반 컬럼 스캔 성능을 보호합니다.

### 2.2 입력 · 검증 · 제약 규칙
- **텍스트 변환**: `VEC_FROM_TEXT('[0.1, 0.2, 0.3]')` 또는 JDBC `CUBRIDVector` / `float[]` 바인딩을 사용합니다.
- **유한성 검증**: `NaN`, `+Inf`, `-Inf`, 빈 배열 `[]`, 파싱 불가 문자열은 입력 시 즉시 거부됩니다(에러 `-1429`). `-0.0`은 `+0.0`으로 정규화됩니다.
- **차원 일치 검사**: 선언된 `VECTOR(N)` 컬럼이나 거리 함수 양측 피연산자의 차원이 다르면 에러 `-1430`이 발생합니다.
- **대소 비교 불가**: `VECTOR` 타입 간 `<`, `<=`, `>`, `>=`, 직접 `ORDER BY embedding`은 허용되지 않습니다(에러 `-1432`). 반드시 `VEC_*_DISTANCE` 함수와 함께 정렬해야 합니다. 동등 비교(`=`, `<>`)와 `IS [NOT] NULL`은 지원됩니다.
- **유틸리티 호환**: `unloaddb` / `loaddb` 라운드트립을 완벽히 지원합니다(인라인 및 1536D OOS 모두 무손실 복원).

---

## 3. 내장 SQL 함수 레퍼런스 (`VEC_*`)

총 **8종**의 네이티브 SQL 함수를 제공합니다.

| 함수명 | 인자 | 반환 타입 | 설명 |
|---|---|---|---|
| `VEC_FROM_TEXT(str)` | `VARCHAR` | `VECTOR` (`VARBIT`) | `'[f1, f2, ...]'` 문자열을 바이너리 `VECTOR`로 파싱 |
| `VEC_TO_TEXT(v)` | `VECTOR` | `VARCHAR` | 바이너리 `VECTOR`를 `'[f1,f2,...]'` 문자열로 변환 |
| `VEC_DIM(v)` | `VECTOR` | `INT` | 벡터의 차원 수 `N` 반환 |
| `VEC_NORM(v)` | `VECTOR` | `DOUBLE` | 벡터의 유클리드 L2 노름 `sqrt(sum(v[i]^2))` 반환 |
| `VEC_L2_DISTANCE(v1, v2)` | `VECTOR, VECTOR` | `DOUBLE` | 유클리드 L2 거리 `sqrt(sum((v1[i]-v2[i])^2))` (낮을수록 유사) |
| `VEC_COSINE_DISTANCE(v1, v2)` | `VECTOR, VECTOR` | `DOUBLE` | 코사인 거리 `1 - cos(v1, v2)` (범위 `[0, 2]`, 낮을수록 유사) |
| `VEC_NEG_INNER_PRODUCT(v1, v2)` | `VECTOR, VECTOR` | `DOUBLE` | 음의 내적 `-dot(v1, v2)` (`ASC` 정렬로 최대 내적 검색용) |
| `VEC_INDEX_STATS([index_name])` | 선택(`VARCHAR`) | `VARCHAR` (JSON) | 서버 실시간 벡터 캐시/인덱스 상태·건전성 진단 JSON 반환 |

### 사용 예시
```sql
-- 1. 텍스트 입력 및 벡터 정보 확인
INSERT INTO documents (id, category, content, embedding)
VALUES (1, 'guide', 'CUBRID Vector', VEC_FROM_TEXT('[0.1, 0.2, 0.3, 0.4]'));

SELECT id, VEC_DIM(embedding) AS dim, VEC_NORM(embedding) AS norm, VEC_TO_TEXT(embedding) AS txt
FROM documents
WHERE id = 1;

-- 2. 코사인 거리 기반 Top-10 유사도 검색
SELECT id, category, VEC_COSINE_DISTANCE(embedding, VEC_FROM_TEXT('[0.1, 0.2, 0.3, 0.4]')) AS dist
FROM documents
ORDER BY dist ASC
LIMIT 10;

-- 3. 서버 전체 벡터 캐시 및 SIMD 상태 확인
SELECT VEC_INDEX_STATS();

-- 4. 특정 인덱스 상세 진단
SELECT VEC_INDEX_STATS('idx_docs_emb');
```

> [!NOTE]
> `VEC_INDEX_STATS()`는 휘발성(volatile) 서버 함수로 처리되어 클라이언트 상수 폴딩 대상에서 제외되며, 호출 시마다 `cub_server`에서 실시간 지표를 수집해 반환합니다.

---

## 4. 벡터 인덱스 DDL 및 생명주기

### 4.1 인덱스 생성 (`CREATE VECTOR INDEX`)
```sql
CREATE VECTOR INDEX <index_name>
    ON <table_name> (<vector_column>)
    [WITH (<option_name> = <value> [, ...])];
```

#### `WITH (...)` 옵션 전체 명세
| 옵션명 (별칭) | 허용 값 | 기본값 | 설명 |
|---|---|---|---|
| `TYPE` | `'HNSW'` | `'HNSW'` | 벡터 인덱스 알고리즘 유형 |
| `METRIC` (`DISTANCE`) | `'COSINE'`, `'L2'` (`'EUCLIDEAN'`), `'IP'` (`'INNER_PRODUCT'`, `'NEG_IP'`) | `'COSINE'` | 거리 메트릭. 검색 시 대응하는 `VEC_*_DISTANCE` 함수와 일치해야 인덱스 스캔(`S_VECTOR_SCAN`) 적용 |
| `M` | `4` ~ `64` | `16` | HNSW 노드당 최대 양방향 연결 수 (클수록 재현율 ↑, 메모리·빌드 시간 ↑) |
| `EF_CONSTRUCTION` | `16` ~ `1024` | `64` | 인덱스 빌드 시 후보 탐색 폭 (클수록 그래프 품질 ↑, 빌드 시간 ↑) |
| `QUANTIZATION` | `'FP32'` (`'NONE'`), `'FP16'` (`'HALF'`), `'INT8'` (`'SQ8'`), `'PQ8'` (`'PQ'`) | `'INT8'` | 그래프 노드 내 벡터 양자화 방식 |
| `STORAGE` (`STORAGE_VERSION`) | `'AUX_TABLE'` (`'AUX'`, `'V1'`, `1`), `'DIRECT_PAGE'` (`'DIRECT'`, `'V2'`, `2`) | `'AUX_TABLE'` | 그래프 저장소 백엔드 선택 |

#### 생성 예시
```sql
-- 기본 권장 설정 (COSINE + INT8 + AUX_TABLE)
CREATE VECTOR INDEX idx_docs_emb ON documents (embedding);

-- 고정밀 2배 압축 (FP16)
CREATE VECTOR INDEX idx_docs_fp16 ON documents (embedding)
WITH (TYPE='HNSW', DISTANCE='COSINE', M=16, EF_CONSTRUCTION=100, QUANTIZATION='FP16');

-- 대규모 1536D 초고압축(64x) + DirectPage v2 고속 스토리지
CREATE VECTOR INDEX idx_docs_v2_pq8 ON documents (embedding)
WITH (TYPE='HNSW', DISTANCE='COSINE', STORAGE='DIRECT_PAGE', QUANTIZATION='PQ8', M=16, EF_CONSTRUCTION=64);
```

### 4.2 인덱스 삭제 (`DROP VECTOR INDEX` / `DROP INDEX`)
두 문법 모두 지원됩니다.
```sql
DROP VECTOR INDEX idx_docs_emb ON documents;
-- 또는 표준 문법 폴백
DROP INDEX idx_docs_emb ON documents;
```

### 4.3 인덱스 재구축 및 툼스톤 정리 (`ALTER VECTOR INDEX`)
대량의 `DELETE` 또는 `UPDATE` 이후 HNSW 그래프에 쌓인 툼스톤(tombstone) 노드를 물리적으로 제거하고 그래프 연결 품질(및 PQ8 코드북)을 복원합니다.
```sql
-- 표준 재구축/압축 문법 (REBUILD와 COMPACT 모두 지원)
ALTER VECTOR INDEX idx_docs_emb ON documents REBUILD;
ALTER VECTOR INDEX idx_docs_emb ON documents COMPACT;

-- 일반 ALTER INDEX 문법도 벡터 인덱스 자동 감지
ALTER INDEX idx_docs_emb ON documents REBUILD;
ALTER INDEX idx_docs_emb ON documents COMPACT;
```
- 기존 인덱스의 `metric`, `M`, `ef_construction`, `quantization`, `storage_version` 및 부모 테이블의 TDE 암호화 설정이 그대로 유지됩니다.
- 완료 시 `xcache` 실행 계획 캐시와 `VectorGraphCache`가 자동 무효화됩니다.

### 4.4 부모 테이블 DDL 자동 연동
다음 DDL 수행 시 연관된 벡터 인덱스와 내부 카탈로그(`_cub_vector_indexes`), 보조 테이블(`__cub_vec_*_meta`, `__cub_vec_*_graph`), 캐시가 자동으로 정리/동기화됩니다.
- **`DROP TABLE tbl`**: 해당 테이블의 모든 벡터 인덱스 및 보조 테이블 자동 삭제
- **`TRUNCATE TABLE tbl`**: 해당 테이블의 모든 벡터 인덱스 그래프 자동 초기화
- **`ALTER TABLE tbl DROP COLUMN emb`**: 해당 벡터 컬럼에 생성된 벡터 인덱스 자동 삭제
- **TDE 상속**: 부모 테이블에 `ENCRYPT = AES` 또는 `ENCRYPT = ARIA`가 설정된 경우, 벡터 보조 테이블에도 동일한 TDE 알고리즘이 자동 적용됩니다.

---

## 5. 스토리지 백엔드 및 양자화 선택 가이드

### 5.1 스토리지 백엔드 비교 (`AUX_TABLE` vs `DIRECT_PAGE`)
| 항목 | `AUX_TABLE` (`v1`, 기본값) | `DIRECT_PAGE` (`v2`) |
|---|---|---|
| 저장 구조 | 보조 테이블 PK B+Tree 기반 노드 조회 | 보조 테이블 힙 기반 + O(1) 메모리 `NodeSlotDirectory` (`node_key -> OID`) + `(volid, pageid, slotid)` 정렬 배치 프리페치 |
| WAL / MVCC / HA / TDE | 100% 자동 지원 | 100% 자동 지원 (v1 스키마·카탈로그·RPC 100% 호환) |
| 콜드 캐시(`vector_cache_size=0` 또는 캐시 미스 다발) 성능 | 노드당 B+Tree 루트→리프 탐색 비용 발생 | B+Tree 탐색 완전 우회, 힙 슬롯 직행 + 페이지 순서 배치 읽기로 I/O 최소화 |
| 재시작 시 동작 | 즉시 조회 가능 | 첫 접근 시 1-pass 순차 스캔으로 `NodeSlotDirectory` 자동 워밍업 |
| 권장 대상 | 중소규모, 보수적 운영 환경 | **캐시 크기 대비 인덱스 크기가 큰 대규모·고차원 운영 환경** |

### 5.2 양자화 방식 비교 (`FP32` / `FP16` / `INT8` / `PQ8`)

#### 실측 벤치마크 (`10,000 × 128D`, COSINE, `M=16`, `efS=64`, 1T, x86_64 AVX2+FMA)
| 양자화 | 벡터당 크기 (128D / 1536D) | 압축률 (128D / 1536D) | 빌드 시간 | Recall@10 (2단계 FP32 재정렬) | P50 지연 | 1T QPS |
|---|---|---:|---:|---:|---:|---:|
| **`FP32`** | 512 B / 6,144 B | 1.0x / 1.0x | 0.44 s | **0.9980** | 0.136 ms | 7,366 |
| **`FP16`** | 256 B / 3,072 B | 2.0x / 2.0x | 1.88 s | **0.9980** | 0.200 ms | 4,857 |
| **`INT8`** (기본) | 136 B / 1,544 B | 3.8x / **4.0x** | 0.52 s | **1.0000** | 0.156 ms | 6,415 |
| **`PQ8`** (ADC) | 32 B / 96 B | **16.0x** / **64.0x** | 1.52 s | **0.9740** | 0.188 ms | 5,354 |

- **PQ8 서브스페이스 자동 결정 규칙**: `dim >= 1024`일 때 서브벡터 크기 16 (`1536D -> 96 subspaces`, 64x 압축), `256 <= dim < 1024`일 때 8 (`768D -> 96 subspaces`, 32x 압축), `dim < 256`일 때 4 (`128D -> 32 subspaces`, 16x 압축). 코드북은 FP16 직렬화되어 `__cub_vec_*_meta`에 영구 저장되며 재시작 후 자동 복원됩니다.
- **2단계 원문 FP32 정밀 재정렬(Reranking)**: `FP16`, `INT8`, `PQ8` 모두 그래프 탐색은 압축 벡터로 고속 수행하고, 최종 후보군(oversampling 적용)은 부모 힙의 원문 `FP32` 벡터로 정확 거리를 재계산하여 최종 Top-K를 반환합니다.

#### 워크로드별 추천 조합
| 시나리오 | 추천 설정 | 이유 |
|---|---|---|
| **일반 RAG / 기본 운영** | `QUANTIZATION='INT8', STORAGE='AUX_TABLE'` | 4배 메모리 절감 + Recall@10 ≈ 1.0 + 빠른 빌드/검색 |
| **금융·의료 등 초정밀 검색** | `QUANTIZATION='FP16'` (또는 `'FP32'`) | 1536D 기준 오차 `<= 5e-6`, FP32 대비 메모리 50% 절감 |
| **수백만~수천만 건 대규모 1536D** | `QUANTIZATION='PQ8', STORAGE='DIRECT_PAGE'` | **64배 메모리 절감**(6 KB → 96 B/vec) + 캐시 미스 시 O(1) DirectPage I/O |

---

## 6. 하이브리드 검색, 옵티마이저 3모드 및 `SHOW TRACE`

### 6.1 옵티마이저 3모드 자동 선택
`SELECT ... FROM tbl [WHERE <filter>] ORDER BY VEC_*_DISTANCE(emb, ?) ASC LIMIT K` 질의 실행 시 옵티마이저는 다음 3가지 전략을 자동으로 판단합니다.

1. **Mode A — B-Tree Pre-Filter**: `WHERE` 조건의 B-Tree 추정 결과 행 수가 `vector_prefilter_threshold`(기본 `2000`) 이하이면 B-Tree로 먼저 후보를 좁힌 뒤 SIMD 정확 거리로 정렬합니다.
2. **Mode B — Stateful Iterative `S_VECTOR_SCAN`**: 벡터 인덱스가 존재하고 거리 함수가 인덱스 `METRIC`과 일치하면 HNSW 그래프를 순회합니다. `WHERE` 필터가 있는 경우 `K`건이 채워질 때까지 `vector_max_scan_tuples`(기본 `20000`) 한도 내에서 동적으로 탐색 폭을 확장(Iterative Scan)하여 **언더필(결과 부족) 현상을 방지**합니다.
3. **Mode C — Sequential SIMD Scan**: 벡터 인덱스가 없거나 메트릭이 불일치할 때 테이블을 순차 스캔하며 AVX-512/AVX2 SIMD로 정확 거리를 계산합니다.

> [!TIP]
> **`S_VECTOR_SCAN`이 활성화되는 SQL 패턴**
> - `ORDER BY VEC_COSINE_DISTANCE(col, ?) ASC LIMIT K` (또는 별칭 `AS d ... ORDER BY d ASC LIMIT K`)
> - `ORDER BY` 방향은 반드시 **`ASC`**여야 하며, **`LIMIT K`** 절이 포함되어야 합니다.
> - 사용한 거리 함수(`VEC_COSINE_DISTANCE`, `VEC_L2_DISTANCE`, `VEC_NEG_INNER_PRODUCT`)가 인덱스의 `METRIC` (`COSINE`, `L2`, `IP`)과 일치해야 합니다.

### 6.2 `SHOW TRACE`로 실행 계획 검증하기
```sql
SET TRACE ON OUTPUT TEXT;

SELECT id, VEC_COSINE_DISTANCE(embedding, VEC_FROM_TEXT('[...]')) AS d
FROM documents
WHERE category = 'policy'
ORDER BY d ASC
LIMIT 10;

SHOW TRACE;
SET TRACE OFF;
```
- **TEXT 출력 확인 포인트**: `SCAN (vector index (documents))` 및 `readrows`, `rows`, `time`이 표시되면 `S_VECTOR_SCAN`이 정상 동작한 것입니다.
- **JSON 출력**: `SET TRACE ON OUTPUT JSON;` 사용 시 `"access": "vector index (documents)"` 항목으로 자동화 모니터링이 가능합니다.

---

## 7. 시스템 파라미터 레퍼런스

`cubrid.conf` 또는 세션/동적 SQL(`SET SYSTEM PARAMETERS '...'`)로 제어할 수 있는 6종의 파라미터입니다.

| 파라미터명 | 기본값 | 최소 ~ 최대 | 동적 변경 | 설명 및 튜닝 가이드 |
|---|---:|---:|:---:|---|
| `vector_cache_size` | `256M` | `0` ~ `64G` | 재시작 필요 | 서버 전역 64-샤드 `VectorGraphCache` 최대 메모리. 전체 활성 인덱스 그래프 크기의 1.2배 이상 권장. `0` 설정 시 캐시 비활성화(디스크 직접 조회) |
| `vector_hnsw_ef_search` | `40` | `1` ~ `4096` | **가능** | 검색 시 HNSW 후보 큐 크기. 재현율(Recall)을 높이려면 `64`~`128`로 상향, 지연을 낮추려면 `32`~`40` 유지 |
| `vector_iterative_scan` | `2` | `0` ~ `2` | **가능** | 필터 검색 시 Iterative Scan 모드. `0`=끄기, `1`=엄격 거리순(`strict_order`), `2`=완화 거리순(`relaxed_order`, 기본값, 고속) |
| `vector_max_scan_tuples` | `20000` | `100` ~ `1000000` | **가능** | Iterative `S_VECTOR_SCAN`에서 단일 질의가 검사할 최대 튜플 상한. 저선택도(1~2%) 필터에서 결과 부족 시 상향 |
| `vector_prefilter_threshold` | `2000` | `0` ~ `100000` | **가능** | B-Tree 필터 추정 행 수가 이 값 이하이면 Mode A(Pre-Filter)를 우선 선택. `0`이면 항상 `S_VECTOR_SCAN` 우선 |
| `vector_oos_threshold` | `256` | `64` ~ `8192` | 재시작 필요 | 이 차원 수 이상인 `VECTOR(N)` 컬럼을 OOS(Out-of-Line Storage)로 자동 저장 |

### 동적 튜닝 예시
```sql
-- 현재 세션의 검색 정밀도 상향 (ef_search=128)
SET SYSTEM PARAMETERS 'vector_hnsw_ef_search=128';

-- 저선택도 필터 검색 상한 확장
SET SYSTEM PARAMETERS 'vector_max_scan_tuples=50000';
```

---

## 8. DBA 운영, 모니터링 및 유지보수 (`VEC_INDEX_STATS`)

### 8.1 글로벌 캐시 및 SIMD 상태 모니터링
```sql
SELECT VEC_INDEX_STATS();
```
반환 JSON 예시:
```json
{
  "registered_indexes": 3,
  "simd_isa": "AVX2_FMA",
  "cache_used_bytes": 18432000,
  "cache_max_bytes": 268435456,
  "cache_hits": 148200,
  "cache_misses": 1240,
  "cache_evictions": 0,
  "cache_hit_ratio": 0.9917
}
```
- `simd_isa`: 활성 SIMD 명령어셋 (`AVX512F`, `AVX2_FMA`, `SCALAR`).
- `cache_hit_ratio`: `0.90` 미만으로 떨어지고 `cache_evictions`가 지속 증가하면 `cubrid.conf`의 `vector_cache_size` 증설 또는 `QUANTIZATION='PQ8'` + `STORAGE='DIRECT_PAGE'` 전환을 권장합니다.

### 8.2 인덱스별 상세 진단 및 JSON 필드 명세
```sql
SELECT VEC_INDEX_STATS('idx_docs_v2_pq8');
```
| JSON 필드 | 설명 |
|---|---|
| `found` | 인덱스 존재 여부 (`true` / `false`) |
| `index_id`, `index_name` | 내부 64비트 인덱스 ID 및 이름 |
| `dim`, `metric`, `quantization` | 차원, 거리 메트릭(`L2`/`COSINE`/`IP`), 양자화(`FP32`/`FP16`/`INT8`/`PQ8`) |
| `storage_version`, `storage_backend` | `1`/`"AUX_TABLE"` 또는 `2`/`"DIRECT_PAGE"` |
| `m`, `ef_construction` | HNSW 빌드 파라미터 |
| `entry_node_id`, `max_level`, `next_node_id`, `version_epoch` | 그래프 진입점, 최대 레벨, 다음 노드 ID, HA/재구축 에폭 |
| `live_nodes`, `tombstone_nodes`, `upper_level_nodes` | 현재 활성 L0 노드 수, 논리 삭제된 툼스톤 수, 상위 레이어 노드 수 |
| `tombstone_ratio` | `tombstone_nodes / (live_nodes + tombstone_nodes)` 비율 |
| `recommend_rebuild` | **`tombstone_ratio >= 0.25 && tombstone_nodes >= 10`** 시 `true` |
| `pq_subspaces`, `pq_compression_ratio` | `PQ8` 사용 시 서브스페이스 수 및 압축 배율 (미사용 시 `0`) |
| `slot_dir_entries`, `slot_dir_hits`, `slot_dir_misses`, `batch_page_sorts` | `DirectPageVectorStore (v2)` O(1) 디렉터리 엔트리/히트/미스/페이지 정렬 배치 횟수 |
| `simd_isa`, `cache_*` | 전역 SIMD ISA 및 `VectorGraphCache` 통계 |

### 8.3 자동화 헬스체크 쿼리 (`JSON_EXTRACT` 연동)
```sql
-- 리빌드가 필요한 벡터 인덱스 목록 조회
SELECT
    index_name,
    class_name,
    JSON_EXTRACT(VEC_INDEX_STATS(index_name), '$.live_nodes')        AS live_nodes,
    JSON_EXTRACT(VEC_INDEX_STATS(index_name), '$.tombstone_nodes')   AS tombstones,
    JSON_EXTRACT(VEC_INDEX_STATS(index_name), '$.tombstone_ratio')   AS tomb_ratio,
    JSON_EXTRACT(VEC_INDEX_STATS(index_name), '$.recommend_rebuild') AS need_rebuild
FROM _cub_vector_indexes;
```
- `need_rebuild = true`가 감지되면 저부하 시간대에 `ALTER VECTOR INDEX <idx> ON <tbl> REBUILD;`를 실행합니다.
- **실측 효과**: 70% 이상 삭제된 그래프에 `REBUILD` 적용 시 그래프 노드 수 ~74% 축소, `tombstone_nodes = 0`, 검색 재현율 및 지연 완전 복구.

### 8.4 내부 카탈로그 및 보조 테이블 관리 주의사항
- **`_cub_vector_indexes`**: 데이터베이스 내 모든 벡터 인덱스 메타데이터를 보관하는 시스템 카탈로그 테이블입니다.
- **`__cub_vec_<16자리 hex>_meta` / `__cub_vec_<16자리 hex>_graph`**: 각 벡터 인덱스의 내부 보조 테이블입니다.
- > [!WARNING]
  > `_cub_vector_indexes` 및 `__cub_vec_*` 보조 테이블을 직접 `UPDATE`/`DELETE`/`DROP`하지 마십시오. 반드시 `CREATE/ALTER/DROP VECTOR INDEX` DDL을 통해서만 관리해야 합니다.

### 8.5 트랜잭션, 크래시 복구, HA, 백업
- **MVCC & `SAVEPOINT`**: `INSERT`/`UPDATE`/`DELETE`는 `TxVectorDelta`에 격리되므로 타 세션은 커밋 전 벡터를 볼 수 없고, `ROLLBACK` / `ROLLBACK TO SAVEPOINT` 시 그래프와 캐시가 정확히 원복됩니다.
- **크래시 복구**: 보조 테이블 변경은 일반 CUBRID WAL에 기록되므로 `kill -9` 등 비정상 종료 후에도 재기동 시 WAL 리두/언두로 자동 복구됩니다.
- **`backupdb` / `restoredb` 및 `unloaddb` / `loaddb`**: 물리 백업(`backupdb`)은 보조 테이블까지 그대로 보존합니다. 논리 백업(`unloaddb`/`loaddb`)으로 원천 테이블을 이관한 뒤에는 `CREATE VECTOR INDEX`로 벡터 인덱스를 재생성하는 것을 권장합니다.

---

## 9. 에러 코드 레퍼런스

| 에러 코드 | 상수명 | 메시지 (한국어) | 주요 원인 및 조치 |
|---:|---|---|---|
| **`-1428`** | `ER_VECTOR_INVALID_DIMENSION` | 벡터 차원은 1 이상 16384 이하이어야 합니다. | `VECTOR(0)` 또는 `VECTOR(20000)` 등 허용 범위 초과 선언 → 차원을 `1..16384`로 수정 |
| **`-1429`** | `ER_VECTOR_INVALID_VALUE` | 잘못된 벡터 리터럴이거나 유한하지 않은 요소(NaN/Inf)가 포함되어 있습니다. | `VEC_FROM_TEXT('[]')`, `NaN`/`Infinity` 포함, 또는 비벡터 컬럼에 벡터 인덱스 생성 시도 → 유한 FP32 배열인지 검증 |
| **`-1430`** | `ER_VECTOR_DIMENSION_MISMATCH` | 벡터 차원이 일치하지 않습니다: 기대값 N, 입력값 M. | `VECTOR(1536)` 컬럼에 1024차원 입력, 또는 서로 다른 차원의 두 벡터에 거리 함수 호출 → 임베딩 모델 출력 차원 일치 확인 |
| **`-1431`** | `ER_VECTOR_INDEX_OPTION_INVALID` | 잘못된 벡터 인덱스 옵션 'K': 사유. | `WITH (...)` 절에 지원하지 않는 옵션 값 지정 → 4.1절 옵션표 참조 |
| **`-1432`** | `ER_VECTOR_ORDER_NOT_SUPPORTED` | VECTOR 타입은 직접 대소 비교를 지원하지 않습니다. 벡터 거리 함수를 사용하십시오. | `WHERE v1 < v2` 또는 `ORDER BY embedding` 직접 사용 → `ORDER BY VEC_COSINE_DISTANCE(embedding, ?) ASC`로 변경 |

---

## 10. JDBC 및 전자정부프레임워크 5.0 (Spring AI / LangChain4j) 연동

### 10.1 JDBC 드라이버 (`cubrid-jdbc-11.4.0-vector.jar`)
- `cubrid.jdbc.driver.CUBRIDVector`: 불변 바이너리 벡터 래퍼 클래스 (`MIN_DIM=1`, `MAX_DIM=16384`, `NaN`/`Inf` 사전 검증, Little-Endian 직렬화).
- `PreparedStatement.setObject(idx, new CUBRIDVector(floatArr))` 및 `setObject(idx, floatArr)` 직접 바인딩 지원.
- `ResultSet.getObject(col, CUBRIDVector.class)` 및 `getObject(col, float[].class)` 직접 조회 지원.

```java
float[] queryVec = embeddingModel.embed("전자정부프레임워크 5.0 RAG 설정");

// INSERT (바이너리 직렬화 전송 - 텍스트 파싱 오버헤드 없음)
try (PreparedStatement ps = conn.prepareStatement(
        "INSERT INTO documents (id, category, content, embedding) VALUES (?, ?, ?, ?)")) {
    ps.setInt(1, 1001);
    ps.setString(2, "manual");
    ps.setString(3, "CUBRID 11.5 Vector Search");
    ps.setObject(4, new CUBRIDVector(queryVec)); // 또는 ps.setObject(4, queryVec)
    ps.executeUpdate();
}

// SELECT Top-10
try (PreparedStatement ps = conn.prepareStatement(
        "SELECT id, content, embedding, VEC_COSINE_DISTANCE(embedding, ?) AS dist "
      + "FROM documents WHERE category = ? ORDER BY dist ASC LIMIT 10")) {
    ps.setObject(1, new CUBRIDVector(queryVec));
    ps.setString(2, "manual");
    try (ResultSet rs = ps.executeQuery()) {
        while (rs.next()) {
            int id = rs.getInt("id");
            float[] emb = rs.getObject("embedding", float[].class);
            double dist = rs.getDouble("dist");
        }
    }
}
```

### 10.2 Spring AI (`CubridVectorStore`) & 순수 JDBC (`CubridEmbeddingStore`)
어댑터 소스 위치: [contrib/spring-ai-cubrid-store](../contrib/spring-ai-cubrid-store/)

- **`CubridVectorStore`** (Spring AI `VectorStore` 구현):
  - `initializeSchema=true` 시 테이블(`VECTOR(N)` + `JSON`) 및 HNSW 인덱스(`CREATE VECTOR INDEX`) 자동 멱등 생성
  - `ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = ?` 기반 배치 업서트
  - Spring AI `Filter.Expression` (`AND`, `OR`, `NOT`, `EQ`, `NE`, `GT`, `GTE`, `LT`, `LTE`, `IN`, `NIN`) → CUBRID `JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.key'))` 자동 SQL 변환
- **`CubridEmbeddingStore`** (외부 의존성 0개, LangChain4j / 순수 JDBC 경량 스토어):
  - `addAll()`, `findRelevant()`, `truncate()`, `removeAll()` 지원 (CUBRID 11.5 실서버 Live E2E 검증 완료)

자세한 폐쇄망 Ollama + JBoss EAP 8 JNDI 설정 예시는 [spring-ai-cubrid-store/README.md](../contrib/spring-ai-cubrid-store/README.md)를 참고하십시오.

---

## 11. 알려진 제약사항

1. **복합/표현식 벡터 인덱스**: 현재 `CREATE VECTOR INDEX`는 단일 `VECTOR(N)` 컬럼만 지원합니다.
2. **파티션 테이블 벡터 인덱스**: 현재 릴리스에서는 비파티션 일반 테이블 기준의 벡터 인덱스를 공식 지원합니다.
3. **온라인 무중단 리빌드**: `ALTER VECTOR INDEX ... REBUILD/COMPACT`는 실행 동안 대상 인덱스 메타 쓰기 락을 사용하므로 저부하 시간대 수행을 권장합니다.
4. **PQ8 초기 학습 데이터**: `QUANTIZATION='PQ8'` 인덱스 생성 시 기존 테이블이 비어 있는 상태에서 소량 단건 입력만 누적되면 초기 코드북이 기본 시드로 동작하므로, 대량 적재 후 `CREATE VECTOR INDEX` 또는 적재 완료 후 `ALTER VECTOR INDEX ... REBUILD`를 수행하면 최적의 PQ8 코드북과 최고 재현율을 얻을 수 있습니다.
