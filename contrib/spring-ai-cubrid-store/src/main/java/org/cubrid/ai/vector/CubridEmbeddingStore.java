/*
 * Copyright 2016 CUBRID Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

package org.cubrid.ai.vector;

import cubrid.jdbc.driver.CUBRIDVector;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;
import java.util.UUID;
import java.util.regex.Pattern;
import javax.sql.DataSource;

/**
 * Lightweight JDBC-native Embedding Store compatible with LangChain4j / eGovFrame 5.0 RAG pipelines
 * running on CUBRID 11.5 VECTOR(N) + VEC_COSINE_DISTANCE.
 */
public class CubridEmbeddingStore {

    public record Match(String id, String text, String metadataJson, double score, double distance) {}

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");

    private final DataSource dataSource;
    private final String tableName;
    private final int dimensions;

    public CubridEmbeddingStore(DataSource dataSource, String tableName, int dimensions) {
        this.dataSource = Objects.requireNonNull(dataSource, "dataSource must not be null");
        if (tableName == null || !SAFE_IDENTIFIER.matcher(tableName).matches()) {
            throw new IllegalArgumentException("Invalid table name: " + tableName);
        }
        this.tableName = tableName;
        this.dimensions = dimensions;
    }

    public void createTableIfNotExists() throws SQLException {
        String ddl =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " (id VARCHAR(64) PRIMARY KEY, content STRING, metadata JSON, embedding VECTOR("
                        + dimensions
                        + "))";
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(ddl)) {
            ps.execute();
        }
    }

    public String add(float[] embedding, String content, String metadataJson) throws SQLException {
        String id = UUID.randomUUID().toString();
        String sql =
                "INSERT INTO " + tableName + " (id, content, metadata, embedding) VALUES (?, ?, ?, ?)";
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setString(1, id);
            ps.setString(2, content);
            ps.setString(3, metadataJson != null ? metadataJson : "{}");
            ps.setObject(4, new CUBRIDVector(embedding));
            ps.executeUpdate();
        }
        return id;
    }

    public List<Match> findRelevant(float[] queryEmbedding, int maxResults, double minScore)
            throws SQLException {
        String sql =
                "SELECT id, content, metadata, VEC_COSINE_DISTANCE(embedding, ?) AS dist "
                        + "FROM "
                        + tableName
                        + " WHERE embedding IS NOT NULL "
                        + "ORDER BY dist ASC LIMIT ?";
        List<Match> results = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setObject(1, new CUBRIDVector(queryEmbedding));
            ps.setInt(2, maxResults);
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    double dist = rs.getDouble("dist");
                    double score = 1.0 - dist;
                    if (score >= minScore) {
                        results.add(
                                new Match(
                                        rs.getString("id"),
                                        rs.getString("content"),
                                        rs.getString("metadata"),
                                        score,
                                        dist));
                    }
                }
            }
        }
        return results;
    }
}
