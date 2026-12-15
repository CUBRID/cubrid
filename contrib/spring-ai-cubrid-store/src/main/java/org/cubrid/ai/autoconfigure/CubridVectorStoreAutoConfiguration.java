/*
 * Copyright 2016 CUBRID Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

package org.cubrid.ai.autoconfigure;

import io.micrometer.observation.ObservationRegistry;
import org.cubrid.ai.vector.CubridVectorStore;
import org.springframework.ai.embedding.BatchingStrategy;
import org.springframework.ai.embedding.EmbeddingModel;
import org.springframework.ai.embedding.TokenCountBatchingStrategy;
import org.springframework.ai.vectorstore.VectorStore;
import org.springframework.ai.vectorstore.observation.VectorStoreObservationConvention;
import org.springframework.beans.factory.ObjectProvider;
import org.springframework.boot.autoconfigure.AutoConfiguration;
import org.springframework.boot.autoconfigure.condition.ConditionalOnBean;
import org.springframework.boot.autoconfigure.condition.ConditionalOnClass;
import org.springframework.boot.autoconfigure.condition.ConditionalOnMissingBean;
import org.springframework.boot.autoconfigure.condition.ConditionalOnProperty;
import org.springframework.boot.autoconfigure.jdbc.JdbcTemplateAutoConfiguration;
import org.springframework.boot.context.properties.EnableConfigurationProperties;
import org.springframework.context.annotation.Bean;
import org.springframework.jdbc.core.JdbcTemplate;

/**
 * Spring Boot 3.5 AutoConfiguration for {@link CubridVectorStore} in eGovFrame 5.1 / Spring AI 1.0.
 */
@AutoConfiguration(after = JdbcTemplateAutoConfiguration.class)
@ConditionalOnClass({VectorStore.class, JdbcTemplate.class, CubridVectorStore.class})
@ConditionalOnProperty(
        prefix = CubridVectorStoreProperties.CONFIG_PREFIX,
        name = "enabled",
        havingValue = "true",
        matchIfMissing = true)
@EnableConfigurationProperties(CubridVectorStoreProperties.class)
public class CubridVectorStoreAutoConfiguration {

    @Bean
    @ConditionalOnMissingBean(VectorStore.class)
    @ConditionalOnBean({JdbcTemplate.class, EmbeddingModel.class})
    public CubridVectorStore cubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            CubridVectorStoreProperties properties,
            ObjectProvider<ObservationRegistry> observationRegistry,
            ObjectProvider<VectorStoreObservationConvention> customObservationConvention,
            ObjectProvider<BatchingStrategy> batchingStrategy) {

        CubridVectorStore.Builder builder =
                CubridVectorStore.builder(jdbcTemplate, embeddingModel)
                        .tableName(properties.getTableName())
                        .dimensions(properties.getDimensions())
                        .columnFormat(properties.getColumnFormat())
                        .flexibleDimension(properties.isFlexibleDimension())
                        .distanceType(properties.getDistanceType())
                        .hnswConfig(properties.getHnsw().toConfig())
                        .initializeSchema(properties.isInitializeSchema())
                        .observationRegistry(observationRegistry.getIfUnique(() -> ObservationRegistry.NOOP))
                        .customObservationConvention(customObservationConvention.getIfAvailable(() -> null))
                        .batchingStrategy(batchingStrategy.getIfUnique(TokenCountBatchingStrategy::new));

        return builder.build();
    }
}
