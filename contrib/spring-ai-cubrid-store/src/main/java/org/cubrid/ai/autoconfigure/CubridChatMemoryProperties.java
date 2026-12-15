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
import org.springframework.boot.context.properties.ConfigurationProperties;

/**
 * Configuration properties for CUBRID JDBC ChatMemory auto-configuration
 * ({@code spring.ai.chat.memory.repository.cubrid.*}).
 */
@ConfigurationProperties(prefix = CubridChatMemoryProperties.CONFIG_PREFIX)
public class CubridChatMemoryProperties {

    public static final String CONFIG_PREFIX = "spring.ai.chat.memory.repository.cubrid";

    private boolean enabled = true;
    private String tableName = CubridChatMemoryRepositoryDialect.DEFAULT_TABLE_NAME;
    private boolean initializeSchema = true;

    public boolean isEnabled() {
        return enabled;
    }

    public void setEnabled(boolean enabled) {
        this.enabled = enabled;
    }

    public String getTableName() {
        return tableName;
    }

    public void setTableName(String tableName) {
        this.tableName = tableName;
    }

    public boolean isInitializeSchema() {
        return initializeSchema;
    }

    public void setInitializeSchema(boolean initializeSchema) {
        this.initializeSchema = initializeSchema;
    }
}
