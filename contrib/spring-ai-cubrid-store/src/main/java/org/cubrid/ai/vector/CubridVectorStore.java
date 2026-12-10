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

import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.ObjectMapper;
import cubrid.jdbc.driver.CUBRIDVector;
import java.sql.PreparedStatement;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.regex.Pattern;
import org.springframework.ai.document.Document;
import org.springframework.ai.embedding.EmbeddingModel;
import org.springframework.ai.vectorstore.SearchRequest;
import org.springframework.ai.vectorstore.VectorStore;
import org.springframework.ai.vectorstore.filter.Filter;
import org.springframework.jdbc.core.BatchPreparedStatementSetter;
import org.springframework.jdbc.core.JdbcTemplate;

/**
 * Spring AI {@link VectorStore} backed by CUBRID 11.5 native VECTOR(N) + VEC_* SIMD functions
 * and HNSW Vector Index. Designed for eGovFrame 5.0 (JDK 21 / Spring Boot 3.5 / JBoss EAP 8)
 * air-gapped RAG deployments with Ollama/vLLM.
 */
public class CubridVectorStore implements VectorStore {

    public enum DistanceType {
        COSINE("VEC_COSINE_DISTANCE"),
        L2("VEC_L2_DISTANCE"),
        NEG_INNER_PRODUCT("VEC_NEG_INNER_PRODUCT");

        private final String sqlFunction;

        DistanceType(String sqlFunction) {
            this.sqlFunction = sqlFunction;
        }

        public String sqlFunction() {
            return sqlFunction;
        }
    }

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");
    private static final ObjectMapper MAPPER = new ObjectMapper();
    private static final TypeReference<Map<String, Object>> MAP_TYPE = new TypeReference<>() {};

    private final JdbcTemplate jdbcTemplate;
    private final EmbeddingModel embeddingModel;
    private final String tableName;
    private final int dimensions;
    private final DistanceType distanceType;

    public CubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            boolean initializeSchema) {
        this.jdbcTemplate = Objects.requireNonNull(jdbcTemplate, "jdbcTemplate must not be null");
        this.embeddingModel = Objects.requireNonNull(embeddingModel, "embeddingModel must not be null");
        if (tableName == null || !SAFE_IDENTIFIER.matcher(tableName).matches()) {
            throw new IllegalArgumentException("Invalid CUBRID table name: " + tableName);
        }
        if (dimensions < CUBRIDVector.MIN_DIM || dimensions > CUBRIDVector.MAX_DIM) {
            throw new IllegalArgumentException("Invalid vector dimensions: " + dimensions);
        }
        this.tableName = tableName;
        this.dimensions = dimensions;
        this.distanceType = (distanceType != null) ? distanceType : DistanceType.COSINE;
        if (initializeSchema) {
            initializeSchema();
        }
    }

    public void initializeSchema() {
        String createTable =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " ("
                        + "id VARCHAR(64) PRIMARY KEY, "
                        + "content STRING, "
                        + "metadata JSON, "
                        + "embedding VECTOR("
                        + dimensions
                        + ")"
                        + ")";
        jdbcTemplate.execute(createTable);
    }

    @Override
    public void add(List<Document> documents) {
        if (documents == null || documents.isEmpty()) {
            return;
        }
        List<float[]> embeddings = embeddingModel.embed(documents, null, null);
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, ?) "
                        + "ON DUPLICATE KEY UPDATE content = VALUES(content), "
                        + "metadata = VALUES(metadata), embedding = VALUES(embedding)";

        jdbcTemplate.batchUpdate(
                sql,
                new BatchPreparedStatementSetter() {
                    @Override
                    public void setValues(PreparedStatement ps, int i) throws SQLException {
                        Document doc = documents.get(i);
                        ps.setString(1, doc.getId());
                        ps.setString(2, doc.getText());
                        try {
                            ps.setString(3, MAPPER.writeValueAsString(doc.getMetadata()));
                        } catch (Exception e) {
                            throw new SQLException("Failed to serialize metadata JSON", e);
                        }
                        ps.setObject(4, new CUBRIDVector(embeddings.get(i)));
                    }

                    @Override
                    public int getBatchSize() {
                        return documents.size();
                    }
                });
    }

    @Override
    public void delete(List<String> idList) {
        if (idList == null || idList.isEmpty()) {
            return;
        }
        String placeholders = String.join(",", Collections.nCopies(idList.size(), "?"));
        jdbcTemplate.update("DELETE FROM " + tableName + " WHERE id IN (" + placeholders + ")", idList.toArray());
    }

    @Override
    public void delete(Filter.Expression filterExpression) {
        List<Object> params = new ArrayList<>();
        String where = buildWhereClause(filterExpression, params);
        if (where.isEmpty()) {
            jdbcTemplate.update("DELETE FROM " + tableName);
        } else {
            jdbcTemplate.update("DELETE FROM " + tableName + " WHERE " + where, params.toArray());
        }
    }

    @Override
    public List<Document> similaritySearch(SearchRequest request) {
        Objects.requireNonNull(request, "SearchRequest must not be null");
        float[] queryVec = embeddingModel.embed(request.getQuery());
        CUBRIDVector cubQuery;
        try {
            cubQuery = new CUBRIDVector(queryVec);
        } catch (SQLException e) {
            throw new IllegalArgumentException("Invalid query embedding vector", e);
        }

        List<Object> params = new ArrayList<>();
        params.add(cubQuery);

        StringBuilder sql = new StringBuilder();
        sql.append("SELECT id, content, metadata, ")
                .append(distanceType.sqlFunction())
                .append("(embedding, ?) AS distance FROM ")
                .append(tableName)
                .append(" WHERE embedding IS NOT NULL");

        if (request.hasFilterExpression()) {
            String filterSql = buildWhereClause(request.getFilterExpression(), params);
            if (!filterSql.isEmpty()) {
                sql.append(" AND (").append(filterSql).append(')');
            }
        }

        sql.append(" ORDER BY distance ASC LIMIT ?");
        params.add(request.getTopK());

        double maxDistance =
                (distanceType == DistanceType.COSINE && request.getSimilarityThreshold() > 0.0)
                        ? (1.0 - request.getSimilarityThreshold())
                        : Double.MAX_VALUE;

        return jdbcTemplate.query(
                sql.toString(),
                ps -> {
                    for (int i = 0; i < params.size(); i++) {
                        ps.setObject(i + 1, params.get(i));
                    }
                },
                (rs, rowNum) -> {
                    double dist = rs.getDouble("distance");
                    if (dist > maxDistance) {
                        return null;
                    }
                    String id = rs.getString("id");
                    String content = rs.getString("content");
                    String metaJson = rs.getString("metadata");
                    Map<String, Object> meta = new HashMap<>();
                    if (metaJson != null && !metaJson.isEmpty()) {
                        try {
                            meta.putAll(MAPPER.readValue(metaJson, MAP_TYPE));
                        } catch (Exception ignored) {
                            // keep raw metadata empty on parse mismatch
                        }
                    }
                    meta.put("distance", dist);
                    return Document.builder().id(id).text(content).metadata(meta).score(1.0 - dist).build();
                }).stream()
                .filter(Objects::nonNull)
                .toList();
    }

    /** Translates Spring AI Filter.Expression into CUBRID JSON_EXTRACT(metadata, '$.key') SQL predicates. */
    private String buildWhereClause(Filter.Expression expr, List<Object> params) {
        if (expr == null) {
            return "";
        }
        switch (expr.type()) {
            case AND:
                return "("
                        + buildWhereClause((Filter.Expression) expr.left(), params)
                        + " AND "
                        + buildWhereClause((Filter.Expression) expr.right(), params)
                        + ")";
            case OR:
                return "("
                        + buildWhereClause((Filter.Expression) expr.left(), params)
                        + " OR "
                        + buildWhereClause((Filter.Expression) expr.right(), params)
                        + ")";
            case NOT:
                return "(NOT " + buildWhereClause((Filter.Expression) expr.left(), params) + ")";
            case EQ:
            case NE:
            case GT:
            case GTE:
            case LT:
            case LTE: {
                Filter.Key key = (Filter.Key) expr.left();
                Filter.Value val = (Filter.Value) expr.right();
                String op =
                        switch (expr.type()) {
                            case EQ -> "=";
                            case NE -> "<>";
                            case GT -> ">";
                            case GTE -> ">=";
                            case LT -> "<";
                            case LTE -> "<=";
                            default -> "=";
                        };
                String safeKey = key.key().replace("'", "");
                params.add(val.value());
                return "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "')) " + op + " ?";
            }
            default:
                throw new UnsupportedOperationException("Unsupported filter expression type: " + expr.type());
        }
    }
}
