/*
 * Copyright 2016 CUBRID Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

package org.cubrid.ai.memory;

import java.util.Objects;
import java.util.regex.Pattern;
import org.springframework.ai.chat.memory.repository.jdbc.JdbcChatMemoryRepositoryDialect;
import org.springframework.jdbc.core.JdbcTemplate;

/**
 * Spring AI 1.0 {@link JdbcChatMemoryRepositoryDialect} for CUBRID 11.5.
 *
 * <p>Enables multi-turn {@code MessageChatMemoryAdvisor}, {@code MessageWindowChatMemory}, and
 * eGovFrame 5.1 Query Compression RAG pipelines to persist conversation history directly in CUBRID
 * without requiring an external Redis server.
 *
 * <p>Uses CUBRID {@code DATETIME} (millisecond precision) for the {@code [timestamp]} column so
 * rapid sequential message inserts preserve exact chronological order.
 */
public class CubridChatMemoryRepositoryDialect implements JdbcChatMemoryRepositoryDialect {

    public static final String DEFAULT_TABLE_NAME = "SPRING_AI_CHAT_MEMORY";
    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");

    private final String tableName;

    public CubridChatMemoryRepositoryDialect() {
        this(DEFAULT_TABLE_NAME);
    }

    public CubridChatMemoryRepositoryDialect(String tableName) {
        if (tableName == null || !SAFE_IDENTIFIER.matcher(tableName).matches()) {
            throw new IllegalArgumentException("Invalid CUBRID chat memory table name: " + tableName);
        }
        this.tableName = tableName;
    }

    public String getTableName() {
        return tableName;
    }

    @Override
    public String getSelectMessagesSql() {
        return "SELECT content, type FROM " + tableName + " WHERE conversation_id = ? ORDER BY [timestamp]";
    }

    @Override
    public String getInsertMessageSql() {
        return "INSERT INTO " + tableName + " (conversation_id, content, type, [timestamp]) VALUES (?, ?, ?, ?)";
    }

    @Override
    public String getSelectConversationIdsSql() {
        return "SELECT DISTINCT conversation_id FROM " + tableName;
    }

    @Override
    public String getDeleteMessagesSql() {
        return "DELETE FROM " + tableName + " WHERE conversation_id = ?";
    }

    /** Creates the CUBRID chat memory table and composite index idempotently. */
    public void createSchemaIfNotExists(JdbcTemplate jdbcTemplate) {
        Objects.requireNonNull(jdbcTemplate, "jdbcTemplate must not be null");
        String ddl =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " ("
                        + "conversation_id VARCHAR(64) NOT NULL, "
                        + "content STRING NOT NULL, "
                        + "type VARCHAR(16) NOT NULL, "
                        + "[timestamp] DATETIME NOT NULL"
                        + ")";
        jdbcTemplate.execute(ddl);

        String idxName = "idx_" + tableName.toLowerCase() + "_conv_ts";
        Integer idxCount =
                jdbcTemplate.queryForObject(
                        "SELECT COUNT(*) FROM db_index WHERE LOWER(class_name) = LOWER(?) AND LOWER(index_name) = LOWER(?)",
                        Integer.class,
                        tableName,
                        idxName);
        if (idxCount == null || idxCount == 0) {
            jdbcTemplate.execute(
                    "CREATE INDEX " + idxName + " ON " + tableName + " (conversation_id, [timestamp])");
        }
    }
}
