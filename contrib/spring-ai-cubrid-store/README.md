# spring-ai-cubrid-store (전자정부프레임워크 5.0 / Spring AI / LangChain4j)

CUBRID 11.5 내장 `VECTOR(N)` 타입, AVX2/AVX-512 SIMD 거리 함수(`VEC_COSINE_DISTANCE`, `VEC_L2_DISTANCE`, `VEC_NEG_INNER_PRODUCT`), 그리고 HNSW `CREATE VECTOR INDEX` (`S_VECTOR_SCAN`)를 전자정부프레임워크 5.0(JDK 21 / Spring Boot 3.5 / JBoss EAP 8) 폐쇄망 RAG 환경에서 즉시 연동하기 위한 공식 어댑터 모듈입니다.

## 주요 기능
- **`CubridVectorStore` (Spring AI `VectorStore`)**
  - `initializeSchema=true` 시 테이블(`VECTOR(N)` + `JSON` 메타데이터)과 HNSW 벡터 인덱스(`CREATE VECTOR INDEX ... [WHERE <pred>] WITH (TYPE='HNSW', DISTANCE='COSINE'|'L2'|'INNER_PRODUCT'|'L1', M=16, EF_CONSTRUCTION=64, QUANTIZATION='INT8'|'FP16'|'PQ8'|'BQ1'|'NONE', STORAGE='AUX_TABLE'|'DIRECT_PAGE', PARALLEL=N)`)를 멱등적으로 자동 생성
  - `ON DUPLICATE KEY UPDATE` 기반 배치 업서트(`CUBRIDVector` / `CUBRIDSparseVector` 바이너리 바인딩)
  - Spring AI `Filter.Expression` (`AND`, `OR`, `NOT`, `EQ`, `NE`, `GT`, `GTE`, `LT`, `LTE`, `IN`, `NIN`) → `JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.key'))` 자동 변환 + Iterative `S_VECTOR_SCAN` 하이브리드 검색
  - Phase 4: `rebuildIndexConcurrently()` 무중단 온라인 리빌드(`ALTER VECTOR INDEX ... REBUILD CONCURRENTLY`) 및 `hybridSearch(query, sparseQuery, topK, rrfK)` 단일 SQL Dense + Sparse `VEC_RRF_SCORE` 하이브리드 검색 지원
- **`CubridEmbeddingStore` (LangChain4j / 순수 JDBC 경량 스토어)**
  - 외부 프레임워크 의존성 0개(JDK 17/21 + `cubrid-jdbc-11.4.0-vector.jar` 단독 실행)
  - 자동 HNSW 인덱스 생성(`BQ1`, `PARALLEL`, 부분 인덱스 `wherePredicate` 지원), 트랜잭션 배치 업서트(`addAll`), JSON 메타데이터 필터링 검색(`findRelevant`), `rebuildIndexConcurrently()`, `hybridFindRelevant()`, `truncate()`/`removeAll()` 지원

## 빠른 시작 (`application.yml` + 폐쇄망 Ollama 예시)

```yaml
spring:
  datasource:
    jndi-name: java:jboss/datasources/CubridDS
  ai:
    ollama:
      base-url: http://10.0.0.50:11434   # 폐쇄망 내부 Ollama 서버
      embedding:
        options:
          model: bge-m3                  # 1024차원 다국어 임베딩 모델
```

```java
@Bean
public VectorStore cubridVectorStore(JdbcTemplate jdbcTemplate, EmbeddingModel embeddingModel) {
    return new CubridVectorStore(
        jdbcTemplate,
        embeddingModel,
        "company_rag_docs",
        1024,
        CubridVectorStore.DistanceType.COSINE,
        new CubridVectorStore.HnswConfig(16, 64, "INT8", true),
        true
    );
}
```

## Live E2E 검증 실행 (CUBRID 11.5 `RelWithDebInfo` + JDBC)
```bash
bash unit_tests/vector/run_e2e_ai_and_ddl.sh
```
