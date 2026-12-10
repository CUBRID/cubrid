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
import java.util.Collection;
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
 * Spring AI {@link VectorStore} backed by CUBRID 11.5 native {@code VECTOR(N)}, AVX2/AVX-512
 * {@code VEC_*} SIMD distance functions, and HNSW {@code CREATE VECTOR INDEX} ({@code S_VECTOR_SCAN}).
 * Designed for eGovFrame 5.0 (JDK 21 / Spring Boot 3.5 / JBoss EAP 8) air-gapped RAG deployments
 * with Ollama/vLLM.
 */
public class CubridVectorStore implements VectorStore {

    public enum DistanceType {
        COSINE("VEC_COSINE_DISTANCE", "COSINE"),
        L2("VEC_L2_DISTANCE", "L2"),
        NEG_INNER_PRODUCT("VEC_NEG_INNER_PRODUCT", "INNER_PRODUCT");

        private final String sqlFunction;
        private final String indexMetric;

        DistanceType(String sqlFunction, String indexMetric) {
            this.sqlFunction = sqlFunction;
            this.indexMetric = indexMetric;
        }

        public String sqlFunction() {
            return sqlFunction;
        }

        public String indexMetric() {
            return indexMetric;
        }
    }

    public record HnswConfig(
            int m, int efConstruction, String quantization, String storage, boolean createIndex) {
        public static HnswConfig defaults() {
            return new HnswConfig(16, 64, "INT8", "AUX_TABLE", true);
        }

        public HnswConfig(int m, int efConstruction, String quantization, boolean createIndex) {
            this(m, efConstruction, quantization, "AUX_TABLE", createIndex);
        }

        public HnswConfig {
            if (m < 4 || m > 64) {
                throw new IllegalArgumentException("HNSW M must be in [4, 64]: " + m);
            }
            if (efConstruction < 16 || efConstruction > 1024) {
                throw new IllegalArgumentException("HNSW EF_CONSTRUCTION must be in [16, 1024]: " + efConstruction);
            }
            if (quantization == null
                    || (!quantization.equalsIgnoreCase("INT8")
                            && !quantization.equalsIgnoreCase("FP16")
                            && !quantization.equalsIgnoreCase("PQ8")
                            && !quantization.equalsIgnoreCase("NONE")
                            && !quantization.equalsIgnoreCase("FP32"))) {
                throw new IllegalArgumentException("Unsupported HNSW quantization: " + quantization);
            }
            if (storage == null || storage.isBlank()) {
                storage = "AUX_TABLE";
            } else if (!storage.equalsIgnoreCase("AUX_TABLE")
                    && !storage.equalsIgnoreCase("DIRECT_PAGE")) {
                throw new IllegalArgumentException("Unsupported HNSW storage backend: " + storage);
            }
        }
    }

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");
    private static final Pattern SAFE_JSON_KEY = Pattern.compile("^[A-Za-z_][A-Za-z0-9_.-]*$");
    private static final ObjectMapper MAPPER = new ObjectMapper();
    private static final TypeReference<Map<String, Object>> MAP_TYPE = new TypeReference<>() {};

    private final JdbcTemplate jdbcTemplate;
    private final EmbeddingModel embeddingModel;
    private final String tableName;
    private final String indexName;
    private final int dimensions;
    private final DistanceType distanceType;
    private final HnswConfig hnswConfig;

    public CubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            boolean initializeSchema) {
        this(
                jdbcTemplate,
                embeddingModel,
                tableName,
                dimensions,
                distanceType,
                HnswConfig.defaults(),
                initializeSchema);
    }

    public CubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            HnswConfig hnswConfig,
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
        this.indexName = "idx_" + tableName + "_emb";
        this.dimensions = dimensions;
        this.distanceType = (distanceType != null) ? distanceType : DistanceType.COSINE;
        this.hnswConfig = (hnswConfig != null) ? hnswConfig : HnswConfig.defaults();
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

        if (hnswConfig.createIndex() && !vectorIndexExists()) {
            String createIndex =
                    "CREATE VECTOR INDEX "
                            + indexName
                            + " ON "
                            + tableName
                            + " (embedding) WITH ("
                            + "TYPE='HNSW', "
                            + "DISTANCE='"
                            + distanceType.indexMetric()
                            + "', "
                            + "M="
                            + hnswConfig.m()
                            + ", "
                            + "EF_CONSTRUCTION="
                            + hnswConfig.efConstruction()
                            + ", "
                            + "QUANTIZATION='"
                            + hnswConfig.quantization().toUpperCase()
                            + "', "
                            + "STORAGE='"
                            + hnswConfig.storage().toUpperCase()
                            + "')";
            jdbcTemplate.execute(createIndex);
        }
    }

    private boolean vectorIndexExists() {
        try {
            Integer cnt =
                    jdbcTemplate.queryForObject(
                            "SELECT COUNT(*) FROM _cub_vector_indexes WHERE LOWER(index_name) = LOWER(?)",
                            Integer.class,
                            indexName);
            return cnt != null && cnt > 0;
        } catch (Exception ignored) {
            // _cub_vector_indexes is lazily created on first CREATE VECTOR INDEX.
            return false;
        }
    }

    public void truncate() {
        jdbcTemplate.execute("TRUNCATE TABLE " + tableName);
    }

    public void dropVectorIndex() {
        if (vectorIndexExists()) {
            jdbcTemplate.execute("DROP VECTOR INDEX " + indexName + " ON " + tableName);
        }
    }

    public void rebuildIndex() {
        if (vectorIndexExists()) {
            jdbcTemplate.execute("ALTER VECTOR INDEX " + indexName + " ON " + tableName + " REBUILD");
        }
    }

    public String getIndexStatsJson() {
        return jdbcTemplate.queryForObject("SELECT VEC_INDEX_STATS(?)", String.class, indexName);
    }

    @Override
    public void add(List<Document> documents) {
        if (documents == null || documents.isEmpty()) {
            return;
        }
        List<String> texts =
                documents.stream().map(d -> (d.getText() != null) ? d.getText() : "").toList();
        List<float[]> embeddings = embeddingModel.embed(texts);
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, ?) "
                        + "ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = ?";

        jdbcTemplate.batchUpdate(
                sql,
                new BatchPreparedStatementSetter() {
                    @Override
                    public void setValues(PreparedStatement ps, int i) throws SQLException {
                        Document doc = documents.get(i);
                        String metaJson;
                        try {
                            metaJson = MAPPER.writeValueAsString(doc.getMetadata());
                        } catch (Exception e) {
                            throw new SQLException("Failed to serialize metadata JSON", e);
                        }
                        CUBRIDVector vec = new CUBRIDVector(embeddings.get(i));
                        ps.setString(1, doc.getId());
                        ps.setString(2, doc.getText());
                        ps.setString(3, metaJson);
                        ps.setObject(4, vec);
                        ps.setString(5, doc.getText());
                        ps.setString(6, metaJson);
                        ps.setObject(7, vec);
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
        jdbcTemplate.update(
                "DELETE FROM " + tableName + " WHERE id IN (" + placeholders + ")", idList.toArray());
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
                    return Document.builder()
                            .id(id)
                            .text(content)
                            .metadata(meta)
                            .score(1.0 - dist)
                            .build();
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
                String safeKey = validateJsonKey(key.key());
                params.add(val.value());
                return "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "')) " + op + " ?";
            }
            case IN:
            case NIN: {
                Filter.Key key = (Filter.Key) expr.left();
                Filter.Value val = (Filter.Value) expr.right();
                String safeKey = validateJsonKey(key.key());
                if (!(val.value() instanceof Collection<?> items) || items.isEmpty()) {
                    return expr.type() == Filter.ExpressionType.IN ? "1 = 0" : "1 = 1";
                }
                List<String> placeholders = new ArrayList<>(items.size());
                for (Object item : items) {
                    params.add(item);
                    placeholders.add("?");
                }
                String op = expr.type() == Filter.ExpressionType.IN ? "IN" : "NOT IN";
                return "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$."
                        + safeKey
                        + "')) "
                        + op
                        + " ("
                        + String.join(", ", placeholders)
                        + ")";
            }
            default:
                throw new UnsupportedOperationException("Unsupported filter expression type: " + expr.type());
        }
    }

    private static String validateJsonKey(String key) {
        if (key == null || !SAFE_JSON_KEY.matcher(key).matches()) {
            throw new IllegalArgumentException("Invalid metadata filter key: " + key);
        }
        return key;
    }
}
