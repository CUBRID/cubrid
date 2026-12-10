# spring-ai-cubrid-store (전자정부프레임워크 5.0 / Spring AI / LangChain4j)

CUBRID 11.5 내장 `VECTOR(N)` 타입 및 SIMD 거리 함수(`VEC_COSINE_DISTANCE`, `VEC_L2_DISTANCE`, `VEC_NEG_INNER_PRODUCT`)와 HNSW 인덱스를 전자정부프레임워크 5.0(JDK 21 / Spring Boot 3.5 / JBoss EAP 8) 폐쇄망 RAG 환경에서 바로 연동하기 위한 공식 어댑터 모듈입니다.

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
        true
    );
}
```
