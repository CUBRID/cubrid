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

import org.cubrid.ai.memory.CubridChatMemoryRepositoryDialect;
import org.springframework.ai.chat.memory.ChatMemoryRepository;
import org.springframework.ai.chat.memory.repository.jdbc.JdbcChatMemoryRepository;
import org.springframework.ai.chat.memory.repository.jdbc.JdbcChatMemoryRepositoryDialect;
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
import org.springframework.transaction.PlatformTransactionManager;

/**
 * Spring Boot 3.5 AutoConfiguration for CUBRID-backed Spring AI 1.0 {@link JdbcChatMemoryRepository}.
 */
@AutoConfiguration(after = JdbcTemplateAutoConfiguration.class)
@ConditionalOnClass({JdbcChatMemoryRepository.class, JdbcTemplate.class})
@ConditionalOnProperty(
        prefix = CubridChatMemoryProperties.CONFIG_PREFIX,
        name = "enabled",
        havingValue = "true",
        matchIfMissing = true)
@EnableConfigurationProperties(CubridChatMemoryProperties.class)
public class CubridChatMemoryAutoConfiguration {

    @Bean
    @ConditionalOnMissingBean(JdbcChatMemoryRepositoryDialect.class)
    public CubridChatMemoryRepositoryDialect cubridChatMemoryRepositoryDialect(
            CubridChatMemoryProperties properties) {
        return new CubridChatMemoryRepositoryDialect(properties.getTableName());
    }

    @Bean
    @ConditionalOnMissingBean(ChatMemoryRepository.class)
    @ConditionalOnBean(JdbcTemplate.class)
    public JdbcChatMemoryRepository cubridJdbcChatMemoryRepository(
            JdbcTemplate jdbcTemplate,
            JdbcChatMemoryRepositoryDialect dialect,
            CubridChatMemoryProperties properties,
            ObjectProvider<PlatformTransactionManager> transactionManagerProvider) {

        if (properties.isInitializeSchema() && dialect instanceof CubridChatMemoryRepositoryDialect cubDialect) {
            cubDialect.createSchemaIfNotExists(jdbcTemplate);
        }

        JdbcChatMemoryRepository.Builder builder =
                JdbcChatMemoryRepository.builder().jdbcTemplate(jdbcTemplate).dialect(dialect);
        PlatformTransactionManager txManager = transactionManagerProvider.getIfAvailable();
        if (txManager != null) {
            builder.transactionManager(txManager);
        }
        return builder.build();
    }
}
