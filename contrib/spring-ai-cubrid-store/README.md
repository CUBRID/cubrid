# spring-ai-cubrid-store (전자정부 표준프레임워크 5.1 / Spring AI 1.0 / LangChain4j 1.0 Starter)

CUBRID 11.5 내장 `VECTOR(N [, FP32|FP16|INT8|BINARY])` / `VECTOR(*)`, `SPARSEVEC(D)`, AVX2/AVX-512/F16C SIMD 거리 함수, 그리고 2-테이블 분리(`_vec` + `_graph`) HNSW `CREATE VECTOR INDEX`를 **전자정부 표준프레임워크 5.1 (JDK 21 / Spring Boot 3.5 / Spring AI 1.0 / LangChain4j 1.0)** 폐쇄망 RAG 환경에 드롭인(Drop-in)으로 연동하는 공식 Starter 모듈입니다.

## 주요 구성 컴포넌트
1. **Spring Boot 3.5 AutoConfiguration Starter (`org.cubrid.ai.autoconfigure`)**
   - `META-INF/spring/org.springframework.boot.autoconfigure.AutoConfiguration.imports` 자동 등록
   - `CubridVectorStoreAutoConfiguration` (`spring.ai.vectorstore.cubrid.*`): `VectorStore` 자동 빈 등록, `ObservationRegistry`(Micrometer) 및 `BatchingStrategy` 자동 주입
   - `CubridChatMemoryAutoConfiguration` (`spring.ai.chat.memory.repository.cubrid.*`): `CubridChatMemoryRepositoryDialect` 및 `JdbcChatMemoryRepository` 자동 빈 등록 + 테이블/인덱스 자동 초기화
2. **`CubridVectorStore` (Spring AI 1.0 `AbstractObservationVectorStore`)**
   - Micrometer 관측성(`db.vector.client.operation`) 및 `BatchingStrategy` 지원
   - 2단계 압축 원본 컬럼(`FP32` / `FP16` / `INT8` / `BINARY`) 및 가변 차원(`VECTOR(*)`, `VECTOR(*, FP16)`) 지원 (`FP16` 1536D = 3,076 B 인라인 저장, OOS 제거)
   - `Filter.Expression` (`AND`, `OR`, `NOT`, `EQ`, `NE`, `GT`, `GTE`, `LT`, `LTE`, `IN`, `NIN`) → `JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.key'))` 자동 변환 + Iterative `S_VECTOR_SCAN`
   - 단일 SQL Dense + Sparse RRF 하이브리드 검색(`hybridSearch` + `VEC_RRF_SCORE`) 및 무중단 온라인 리빌드(`rebuildIndexConcurrently`)
3. **`CubridChatMemoryRepositoryDialect` (Spring AI 1.0 `JdbcChatMemoryRepositoryDialect`)**
   - Redis 없이 CUBRID 단일 DB로 `MessageChatMemoryAdvisor` / `MessageWindowChatMemory` / 질의 압축(Query Compression) 멀티턴 대화 영속화
   - CUBRID 밀리초 정밀도 `DATETIME` 기반 `[timestamp]` 정렬 및 `(conversation_id, [timestamp])` 복합 인덱스 자동 생성
4. **`CubridLangChain4jEmbeddingStore` (공식 LangChain4j 1.0 `EmbeddingStore<TextSegment>`)**
   - LangChain4j `EmbeddingStore<TextSegment>` 표준 인터페이스 완전 구현 (`EmbeddingStoreContentRetriever` 드롭인 호환)
   - LangChain4j `Filter` (`And`, `Or`, `Not`, `IsEqualTo`, `IsNotEqualTo`, `IsGreaterThan*`, `IsLessThan*`, `IsIn`, `IsNotIn`) SQL 변환 및 `VECTOR(N, FP16/INT8/BINARY)` / `VECTOR(*)` 지원
5. **`CubridEmbeddingStore` (프레임워크 무의존 경량 JDBC 스토어)**
   - 외부 의존성 없이 JDK + `cubrid-jdbc-11.4.0-vector.jar`만으로 단독 실행

## 빠른 시작 (eGovFrame 5.1 `application.yml` — Redis 없이 CUBRID 단독 RAG + ChatMemory)

```yaml
spring:
  datasource:
    driver-class-name: cubrid.jdbc.driver.CUBRIDDriver
    url: jdbc:cubrid:localhost:33000:egovdb:::?charset=utf-8
    username: dba
    password: ""
  ai:
    ollama:
      base-url: http://10.0.0.50:11434          # 폐쇄망 내부 Ollama 서버
      embedding:
        options:
          model: bge-m3                         # 1024차원 다국어 임베딩
    vectorstore:
      cubrid:
        table-name: egov_rag_docs
        dimensions: 1024
        column-format: FP16                     # 2x 절감 + 인라인 저장
        flexible-dimension: false               # true 시 VECTOR(*, FP16)
        distance-type: COSINE
        initialize-schema: true
        hnsw:
          m: 16
          ef-construction: 64
          quantization: FP16
          storage: DIRECT_PAGE
    chat:
      memory:
        repository:
          cubrid:
            table-name: SPRING_AI_CHAT_MEMORY
            initialize-schema: true
```

위 설정만으로 `VectorStore`와 `ChatMemoryRepository` 빈이 자동 등록되므로, 별도 설정 코드 없이 eGovFrame 5.1의 `QuestionAnswerAdvisor`, `MessageChatMemoryAdvisor`에 바로 주입할 수 있습니다.

## 빌드 및 라이브 E2E 검증 실행

```bash
# 1. 단위 테스트 (AutoConfiguration 검증)
JAVA_HOME=/usr/lib/jvm/java-17-openjdk-17.0.18.0.8-1.el8.x86_64 \
  ../../pl_engine/gradlew --no-daemon test

# 2. CUBRID 11.5 라이브 E2E 통합 테스트 (Spring AI + ChatMemory + LangChain4j)
JAVA_HOME=/usr/lib/jvm/java-17-openjdk-17.0.18.0.8-1.el8.x86_64 \
  ../../pl_engine/gradlew --no-daemon test \
  -Dcubrid.e2e.url="jdbc:cubrid:localhost:33000:testdb:::?charset=utf-8"

# 3. 경량 JDBC CubridEmbeddingStore + DDL 라이브 E2E
bash ../../unit_tests/vector/run_e2e_ai_and_ddl.sh
```
