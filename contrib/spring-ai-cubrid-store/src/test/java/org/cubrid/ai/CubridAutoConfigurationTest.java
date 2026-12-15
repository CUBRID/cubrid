package org.cubrid.ai;

import static org.assertj.core.api.Assertions.assertThat;
import static org.mockito.Mockito.mock;

import io.micrometer.observation.tck.TestObservationRegistry;
import javax.sql.DataSource;
import org.cubrid.ai.autoconfigure.CubridChatMemoryAutoConfiguration;
import org.cubrid.ai.autoconfigure.CubridVectorStoreAutoConfiguration;
import org.cubrid.ai.memory.CubridChatMemoryRepositoryDialect;
import org.cubrid.ai.vector.CubridVectorStore;
import org.junit.jupiter.api.Test;
import org.springframework.ai.chat.memory.ChatMemoryRepository;
import org.springframework.ai.chat.memory.repository.jdbc.JdbcChatMemoryRepository;
import org.springframework.ai.chat.memory.repository.jdbc.JdbcChatMemoryRepositoryDialect;
import org.springframework.ai.embedding.EmbeddingModel;
import org.springframework.ai.vectorstore.VectorStore;
import org.springframework.boot.autoconfigure.AutoConfigurations;
import org.springframework.boot.test.context.runner.ApplicationContextRunner;
import org.springframework.jdbc.core.JdbcTemplate;

class CubridAutoConfigurationTest {

    private final ApplicationContextRunner contextRunner =
            new ApplicationContextRunner()
                    .withConfiguration(
                            AutoConfigurations.of(
                                    CubridVectorStoreAutoConfiguration.class,
                                    CubridChatMemoryAutoConfiguration.class));

    @Test
    void autoConfiguresCubridVectorStoreAndChatMemoryFromProperties() {
        TestObservationRegistry registry = TestObservationRegistry.create();
        JdbcTemplate mockJdbcTemplate = new JdbcTemplate(mock(DataSource.class));
        contextRunner
                .withBean(JdbcTemplate.class, () -> mockJdbcTemplate)
                .withBean(EmbeddingModel.class, () -> mock(EmbeddingModel.class))
                .withBean(TestObservationRegistry.class, () -> registry)
                .withPropertyValues(
                        "spring.ai.vectorstore.cubrid.table-name=egov_docs",
                        "spring.ai.vectorstore.cubrid.dimensions=1024",
                        "spring.ai.vectorstore.cubrid.column-format=FP16",
                        "spring.ai.vectorstore.cubrid.flexible-dimension=true",
                        "spring.ai.vectorstore.cubrid.distance-type=COSINE",
                        "spring.ai.vectorstore.cubrid.initialize-schema=false",
                        "spring.ai.vectorstore.cubrid.hnsw.m=24",
                        "spring.ai.vectorstore.cubrid.hnsw.ef-construction=128",
                        "spring.ai.vectorstore.cubrid.hnsw.quantization=FP16",
                        "spring.ai.vectorstore.cubrid.hnsw.storage=DIRECT_PAGE",
                        "spring.ai.chat.memory.repository.cubrid.table-name=EGOV_CHAT_MEM",
                        "spring.ai.chat.memory.repository.cubrid.initialize-schema=false")
                .run(
                        context -> {
                            assertThat(context).hasSingleBean(VectorStore.class);
                            assertThat(context).hasSingleBean(CubridVectorStore.class);
                            CubridVectorStore store = context.getBean(CubridVectorStore.class);
                            assertThat(store.getTableName()).isEqualTo("egov_docs");
                            assertThat(store.getDimensions()).isEqualTo(1024);
                            assertThat(store.getColumnFormat())
                                    .isEqualTo(CubridVectorStore.VectorColumnFormat.FP16);
                            assertThat(store.isFlexibleDimension()).isTrue();

                            assertThat(context).hasSingleBean(JdbcChatMemoryRepositoryDialect.class);
                            assertThat(context).hasSingleBean(ChatMemoryRepository.class);
                            assertThat(context).hasSingleBean(JdbcChatMemoryRepository.class);
                            CubridChatMemoryRepositoryDialect dialect =
                                    context.getBean(CubridChatMemoryRepositoryDialect.class);
                            assertThat(dialect.getTableName()).isEqualTo("EGOV_CHAT_MEM");
                            assertThat(dialect.getSelectMessagesSql()).contains("[timestamp]");
                            assertThat(dialect.getInsertMessageSql()).contains("VALUES (?, ?, ?, ?)");
                        });
    }

    @Test
    void respectsEnabledFalseFlags() {
        contextRunner
                .withBean(JdbcTemplate.class, () -> mock(JdbcTemplate.class))
                .withBean(EmbeddingModel.class, () -> mock(EmbeddingModel.class))
                .withPropertyValues(
                        "spring.ai.vectorstore.cubrid.enabled=false",
                        "spring.ai.chat.memory.repository.cubrid.enabled=false")
                .run(
                        context -> {
                            assertThat(context).doesNotHaveBean(VectorStore.class);
                            assertThat(context).doesNotHaveBean(ChatMemoryRepository.class);
                            assertThat(context).doesNotHaveBean(JdbcChatMemoryRepositoryDialect.class);
                        });
    }
}
