package org.cubrid.ai;

import static org.assertj.core.api.Assertions.assertThat;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import cubrid.jdbc.driver.CUBRIDSparseVector;
import dev.langchain4j.data.document.Metadata;
import dev.langchain4j.data.embedding.Embedding;
import dev.langchain4j.data.segment.TextSegment;
import dev.langchain4j.store.embedding.EmbeddingMatch;
import dev.langchain4j.store.embedding.EmbeddingSearchRequest;
import dev.langchain4j.store.embedding.EmbeddingSearchResult;
import dev.langchain4j.store.embedding.EmbeddingStore;
import dev.langchain4j.store.embedding.filter.MetadataFilterBuilder;
import io.micrometer.observation.ObservationRegistry;
import io.micrometer.observation.tck.TestObservationRegistry;
import io.micrometer.observation.tck.TestObservationRegistryAssert;
import java.util.List;
import java.util.Map;
import javax.sql.DataSource;
import org.cubrid.ai.autoconfigure.CubridChatMemoryAutoConfiguration;
import org.cubrid.ai.autoconfigure.CubridVectorStoreAutoConfiguration;
import org.cubrid.ai.langchain4j.CubridLangChain4jEmbeddingStore;
import org.cubrid.ai.vector.CubridVectorStore;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.springframework.ai.chat.memory.ChatMemory;
import org.springframework.ai.chat.memory.ChatMemoryRepository;
import org.springframework.ai.chat.memory.MessageWindowChatMemory;
import org.springframework.ai.chat.messages.AssistantMessage;
import org.springframework.ai.chat.messages.Message;
import org.springframework.ai.chat.messages.SystemMessage;
import org.springframework.ai.chat.messages.UserMessage;
import org.springframework.ai.document.Document;
import org.springframework.ai.embedding.AbstractEmbeddingModel;
import org.springframework.ai.embedding.EmbeddingModel;
import org.springframework.ai.embedding.EmbeddingRequest;
import org.springframework.ai.embedding.EmbeddingResponse;
import org.springframework.ai.vectorstore.SearchRequest;
import org.springframework.ai.vectorstore.VectorStore;
import org.springframework.ai.vectorstore.filter.FilterExpressionBuilder;
import org.springframework.boot.autoconfigure.AutoConfigurations;
import org.springframework.boot.test.context.runner.ApplicationContextRunner;
import org.springframework.jdbc.core.JdbcTemplate;
import org.springframework.jdbc.datasource.DriverManagerDataSource;

/**
 * Live eGovFrame 5.1 E2E integration tests against a running CUBRID 11.5 OptDebug server.
 * Activated via {@code -Dcubrid.e2e.url=jdbc:cubrid:localhost:<port>:<db>:::?charset=utf-8}.
 */
class CubridEgov51LiveE2ETest {

    private static String jdbcUrl;
    private static String jdbcUser;
    private static String jdbcPassword;
    private static DataSource dataSource;
    private static JdbcTemplate jdbcTemplate;
    private static final int DIM = 16;

    /** Deterministic keyword-seeded 16D embedding model for reproducible air-gapped RAG tests. */
    private static final EmbeddingModel DETERMINISTIC_EMBEDDING_MODEL =
            new AbstractEmbeddingModel() {
                @Override
                public EmbeddingResponse call(EmbeddingRequest request) {
                    List<org.springframework.ai.embedding.Embedding> results =
                            new java.util.ArrayList<>();
                    List<String> inputs = request.getInstructions();
                    for (int idx = 0; idx < inputs.size(); idx++) {
                        results.add(new org.springframework.ai.embedding.Embedding(embedText(inputs.get(idx)), idx));
                    }
                    return new EmbeddingResponse(results);
                }

                @Override
                public float[] embed(Document document) {
                    return embedText(document.getText());
                }
            };

    private static float[] embedText(String text) {
        String t = (text == null) ? "" : text;
        float[] v = new float[DIM];
        if (t.contains("전자정부") || t.contains("eGovFrame")) {
            v[0] = 0.95f;
            v[1] = 0.25f;
        } else if (t.contains("예산") || t.contains("재정")) {
            v[2] = 0.95f;
            v[3] = 0.25f;
        } else if (t.contains("보안") || t.contains("암호화")) {
            v[4] = 0.95f;
            v[5] = 0.25f;
        } else {
            v[6] = 0.95f;
            v[7] = 0.25f;
        }
        for (int k = 8; k < DIM; k++) {
            v[k] = 0.05f * (((t.hashCode() >> (k - 8)) & 3) + 1);
        }
        return v;
    }

    @BeforeAll
    static void setupConnection() {
        jdbcUrl = System.getProperty("cubrid.e2e.url", "");
        jdbcUser = System.getProperty("cubrid.e2e.user", "dba");
        jdbcPassword = System.getProperty("cubrid.e2e.password", "");
        assumeTrue(!jdbcUrl.isBlank(), "Skipping live CUBRID E2E tests (set -Dcubrid.e2e.url)");

        DriverManagerDataSource ds = new DriverManagerDataSource();
        ds.setDriverClassName("cubrid.jdbc.driver.CUBRIDDriver");
        ds.setUrl(jdbcUrl);
        ds.setUsername(jdbcUser);
        ds.setPassword(jdbcPassword);
        dataSource = ds;
        jdbcTemplate = new JdbcTemplate(ds);
    }

    @Test
    void testSpringBootAutoConfiguredVectorStoreWithFp16AndObservation() {
        TestObservationRegistry registry = TestObservationRegistry.create();
        new ApplicationContextRunner()
                .withConfiguration(AutoConfigurations.of(CubridVectorStoreAutoConfiguration.class))
                .withBean(JdbcTemplate.class, () -> jdbcTemplate)
                .withBean(EmbeddingModel.class, () -> DETERMINISTIC_EMBEDDING_MODEL)
                .withBean(ObservationRegistry.class, () -> registry)
                .withPropertyValues(
                        "spring.ai.vectorstore.cubrid.table-name=egov51_rag_fp16",
                        "spring.ai.vectorstore.cubrid.dimensions=16",
                        "spring.ai.vectorstore.cubrid.column-format=FP16",
                        "spring.ai.vectorstore.cubrid.distance-type=COSINE",
                        "spring.ai.vectorstore.cubrid.initialize-schema=true",
                        "spring.ai.vectorstore.cubrid.hnsw.m=8",
                        "spring.ai.vectorstore.cubrid.hnsw.ef-construction=32",
                        "spring.ai.vectorstore.cubrid.hnsw.quantization=FP16",
                        "spring.ai.vectorstore.cubrid.hnsw.storage=DIRECT_PAGE")
                .run(
                        context -> {
                            assertThat(context).hasSingleBean(VectorStore.class);
                            CubridVectorStore store = context.getBean(CubridVectorStore.class);

                            store.add(
                                    List.of(
                                            new Document(
                                                    "doc-1",
                                                    "전자정부 표준프레임워크 5.1 Spring AI RAG 가이드",
                                                    Map.of("dept", "AI", "year", 2026)),
                                            new Document(
                                                    "doc-2",
                                                    "2026년 공공 재정 예산 집행 지침",
                                                    Map.of("dept", "FIN", "year", 2026)),
                                            new Document(
                                                    "doc-3",
                                                    "폐쇄망 TDE 암호화 보안 기준서",
                                                    Map.of("dept", "SEC", "year", 2025))));

                            // Verify true Stage 2 FP16 column storage size: 4B header + 16*2B = 36B
                            Integer byteLen =
                                    jdbcTemplate.queryForObject(
                                            "SELECT OCTET_LENGTH(embedding) FROM egov51_rag_fp16 WHERE id = 'doc-1'",
                                            Integer.class);
                            assertThat(byteLen).isEqualTo(36);

                            // Verify Stage 3 split_vec_table=true / storage_format_ver=2
                            String statsJson = store.getIndexStatsJson();
                            assertThat(statsJson)
                                    .contains("\"storage_format_ver\":2")
                                    .contains("\"split_vec_table\":true");

                            // Filtered similarity search with Spring AI Filter.Expression
                            FilterExpressionBuilder fb = new FilterExpressionBuilder();
                            List<Document> hits =
                                    store.similaritySearch(
                                            SearchRequest.builder()
                                                    .query("전자정부 5.1 AI 검색")
                                                    .topK(2)
                                                    .filterExpression(
                                                            fb.and(fb.eq("dept", "AI"), fb.gte("year", 2026))
                                                                    .build())
                                                    .build());
                            assertThat(hits).hasSize(1);
                            assertThat(hits.get(0).getId()).isEqualTo("doc-1");
                            assertThat(hits.get(0).getScore()).isGreaterThan(0.9);

                            // Verify Spring AI AbstractObservationVectorStore recorded Micrometer observations
                            TestObservationRegistryAssert.assertThat(registry)
                                    .hasObservationWithNameEqualTo("db.vector.client.operation");

                            // Online concurrent rebuild + Filter-based delete
                            store.rebuildIndexConcurrently();
                            store.delete(fb.eq("dept", "SEC").build());
                            Integer remaining =
                                    jdbcTemplate.queryForObject(
                                            "SELECT COUNT(*) FROM egov51_rag_fp16", Integer.class);
                            assertThat(remaining).isEqualTo(2);
                        });
    }

    @Test
    void testFlexibleVectorColumnAndHybridRrfSearch() throws Exception {
        CubridVectorStore store =
                CubridVectorStore.builder(jdbcTemplate, DETERMINISTIC_EMBEDDING_MODEL)
                        .tableName("egov51_flex_hybrid")
                        .dimensions(DIM)
                        .columnFormat(CubridVectorStore.VectorColumnFormat.FP16)
                        .flexibleDimension(true)
                        .distanceType(CubridVectorStore.DistanceType.COSINE)
                        .hnswConfig(new CubridVectorStore.HnswConfig(8, 32, "INT8", true))
                        .initializeSchema(true)
                        .build();

        jdbcTemplate.execute("ALTER TABLE egov51_flex_hybrid ADD COLUMN sparse_emb SPARSEVEC(10000)");

        store.add(
                List.of(
                        new Document("h1", "전자정부 표준프레임워크 RAG", Map.of("tag", "egov")),
                        new Document("h2", "공공 재정 예산 보고서", Map.of("tag", "budget")),
                        new Document("h3", "폐쇄망 보안 정책", Map.of("tag", "sec"))));

        // Populate sparse vectors (simulating BGE-M3 / BM25 token weights)
        jdbcTemplate.update(
                "UPDATE egov51_flex_hybrid SET sparse_emb = ? WHERE id = 'h1'",
                new CUBRIDSparseVector(10000, new int[] {10, 42}, new float[] {0.9f, 0.7f}));
        jdbcTemplate.update(
                "UPDATE egov51_flex_hybrid SET sparse_emb = ? WHERE id = 'h2'",
                new CUBRIDSparseVector(10000, new int[] {20, 99}, new float[] {0.8f, 0.6f}));
        jdbcTemplate.update(
                "UPDATE egov51_flex_hybrid SET sparse_emb = ? WHERE id = 'h3'",
                new CUBRIDSparseVector(10000, new int[] {10, 77}, new float[] {0.3f, 0.9f}));

        jdbcTemplate.execute(
                "CREATE VECTOR INDEX idx_egov51_hybrid_sp ON egov51_flex_hybrid (sparse_emb)");

        CUBRIDSparseVector sparseQuery =
                new CUBRIDSparseVector(10000, new int[] {10, 42}, new float[] {1.0f, 0.8f});
        List<Document> hybridHits = store.hybridSearch("전자정부 AI 가이드", sparseQuery, 2, 60);
        assertThat(hybridHits).isNotEmpty();
        assertThat(hybridHits.get(0).getId()).isEqualTo("h1");
    }

    @Test
    void testSpringAiChatMemoryMultiTurnPersistenceWithoutRedis() {
        new ApplicationContextRunner()
                .withConfiguration(AutoConfigurations.of(CubridChatMemoryAutoConfiguration.class))
                .withBean(JdbcTemplate.class, () -> jdbcTemplate)
                .withPropertyValues(
                        "spring.ai.chat.memory.repository.cubrid.table-name=EGOV51_CHAT_MEMORY",
                        "spring.ai.chat.memory.repository.cubrid.initialize-schema=true")
                .run(
                        context -> {
                            assertThat(context).hasSingleBean(ChatMemoryRepository.class);
                            ChatMemoryRepository repo = context.getBean(ChatMemoryRepository.class);
                            ChatMemory memory =
                                    MessageWindowChatMemory.builder()
                                            .chatMemoryRepository(repo)
                                            .maxMessages(4)
                                            .build();

                            String convId = "egov-session-001";
                            memory.add(convId, new SystemMessage("당신은 공공행정 AI 비서입니다."));
                            memory.add(convId, new UserMessage("전자정부 5.1의 핵심 변경점은?"));
                            memory.add(convId, new AssistantMessage("Spring AI RAG 및 MCP 서버 3종이 핵심입니다."));
                            memory.add(convId, new UserMessage("CUBRID 벡터와 바로 연동되나요?"));
                            memory.add(convId, new AssistantMessage("네, Redis 없이 CUBRID 단일 DB로 동작합니다."));

                            List<Message> history = memory.get(convId);
                            // Window size=4 keeps SystemMessage + last 3 turns (or latest 4 messages)
                            assertThat(history).hasSize(4);
                            assertThat(history.get(history.size() - 1).getText())
                                    .contains("Redis 없이 CUBRID 단일 DB");

                            assertThat(repo.findConversationIds()).contains(convId);

                            memory.clear(convId);
                            assertThat(memory.get(convId)).isEmpty();
                        });
    }

    @Test
    void testOfficialLangChain4jEmbeddingStoreDropIn() {
        EmbeddingStore<TextSegment> store =
                CubridLangChain4jEmbeddingStore.builder(dataSource)
                        .tableName("egov51_lc4j_store")
                        .dimensions(DIM)
                        .columnFormat(CubridVectorStore.VectorColumnFormat.FP16)
                        .distanceType(CubridVectorStore.DistanceType.COSINE)
                        .hnswConfig(new CubridVectorStore.HnswConfig(8, 32, "FP16", true))
                        .initializeSchema(true)
                        .build();

        TextSegment s1 =
                TextSegment.from(
                        "전자정부 표준프레임워크 LangChain4j RAG 문서",
                        Metadata.from(Map.of("dept", "AI", "year", 2026)));
        TextSegment s2 =
                TextSegment.from(
                        "공공 재정 회계 감사 매뉴얼",
                        Metadata.from(Map.of("dept", "FIN", "year", 2024)));
        TextSegment s3 =
                TextSegment.from(
                        "전자정부 표준프레임워크 구버전 아카이브",
                        Metadata.from(Map.of("dept", "AI", "year", 2023)));

        store.addAll(
                List.of("lc-1", "lc-2", "lc-3"),
                List.of(
                        Embedding.from(embedText(s1.text())),
                        Embedding.from(embedText(s2.text())),
                        Embedding.from(embedText(s3.text()))),
                List.of(s1, s2, s3));

        EmbeddingSearchResult<TextSegment> result =
                store.search(
                        EmbeddingSearchRequest.builder()
                                .queryEmbedding(Embedding.from(embedText("전자정부 RAG")))
                                .maxResults(5)
                                .minScore(0.5)
                                .filter(
                                        MetadataFilterBuilder.metadataKey("dept")
                                                .isEqualTo("AI")
                                                .and(
                                                        MetadataFilterBuilder.metadataKey("year")
                                                                .isGreaterThanOrEqualTo(2025)))
                                .build());

        assertThat(result.matches()).hasSize(1);
        EmbeddingMatch<TextSegment> top = result.matches().get(0);
        assertThat(top.embeddingId()).isEqualTo("lc-1");
        assertThat(top.embedded().text()).contains("LangChain4j RAG");
        assertThat(top.embedded().metadata().getString("dept")).isEqualTo("AI");
        assertThat(top.embedding()).isNotNull();
        assertThat(top.embedding().dimension()).isEqualTo(DIM);

        // Filter-based removeAll + id-based remove
        store.removeAll(MetadataFilterBuilder.metadataKey("year").isLessThan(2025));
        Integer remaining =
                jdbcTemplate.queryForObject("SELECT COUNT(*) FROM egov51_lc4j_store", Integer.class);
        assertThat(remaining).isEqualTo(1);

        store.remove("lc-1");
        Integer afterRemove =
                jdbcTemplate.queryForObject("SELECT COUNT(*) FROM egov51_lc4j_store", Integer.class);
        assertThat(afterRemove).isEqualTo(0);
    }
}
