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
import cubrid.jdbc.driver.CUBRIDSparseVector;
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
import org.springframework.ai.vectorstore.AbstractVectorStoreBuilder;
import org.springframework.ai.vectorstore.SearchRequest;
import org.springframework.ai.vectorstore.filter.Filter;
import org.springframework.ai.vectorstore.observation.AbstractObservationVectorStore;
import org.springframework.ai.vectorstore.observation.VectorStoreObservationContext;
import org.springframework.jdbc.core.BatchPreparedStatementSetter;
import org.springframework.jdbc.core.JdbcTemplate;

/**
 * Spring AI 1.0 {@link AbstractObservationVectorStore} backed by CUBRID 11.5 native
 * {@code VECTOR(N [, FP32|FP16|INT8|BINARY])} / {@code VECTOR(*)}, AVX2/AVX-512/F16C SIMD
 * {@code VEC_*} distance functions, and 2-table split HNSW {@code CREATE VECTOR INDEX}
 * ({@code S_VECTOR_SCAN}).
 *
 * <p>Designed for eGovFrame 5.1 (JDK 21 / Spring Boot 3.5 / Spring AI 1.0) air-gapped RAG
 * deployments with Ollama, vLLM, or ONNX local embedding models.
 */
public class CubridVectorStore extends AbstractObservationVectorStore {

    public enum DistanceType {
        COSINE("VEC_COSINE_DISTANCE", "COSINE"),
        L2("VEC_L2_DISTANCE", "L2"),
        NEG_INNER_PRODUCT("VEC_NEG_INNER_PRODUCT", "INNER_PRODUCT"),
        L1("VEC_L1_DISTANCE", "L1");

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

    /**
     * Storage format of the original vector column (CUBRID 11.5 Stage 2 polymorphic vector columns).
     * {@code FP16} fits 1536D vectors inline (3,076 B &lt; 4,048 B OOS threshold) without overflow pages.
     */
    public enum VectorColumnFormat {
        FP32("FP32"),
        FP16("FP16"),
        INT8("INT8"),
        BINARY("BINARY");

        private final String sqlName;

        VectorColumnFormat(String sqlName) {
            this.sqlName = sqlName;
        }

        public String sqlName() {
            return sqlName;
        }
    }

    public record HnswConfig(
            int m,
            int efConstruction,
            String quantization,
            String storage,
            int parallel,
            String wherePredicate,
            boolean createIndex) {
        public static HnswConfig defaults() {
            return new HnswConfig(16, 64, "INT8", "AUX_TABLE", 0, null, true);
        }

        public HnswConfig(int m, int efConstruction, String quantization, boolean createIndex) {
            this(m, efConstruction, quantization, "AUX_TABLE", 0, null, createIndex);
        }

        public HnswConfig(
                int m, int efConstruction, String quantization, String storage, boolean createIndex) {
            this(m, efConstruction, quantization, storage, 0, null, createIndex);
        }

        public HnswConfig {
            if (m < 4 || m > 64) {
                throw new IllegalArgumentException("HNSW M must be in [4, 64]: " + m);
            }
            if (efConstruction < 16 || efConstruction > 1024) {
                throw new IllegalArgumentException(
                        "HNSW EF_CONSTRUCTION must be in [16, 1024]: " + efConstruction);
            }
            if (quantization == null
                    || (!quantization.equalsIgnoreCase("INT8")
                            && !quantization.equalsIgnoreCase("FP16")
                            && !quantization.equalsIgnoreCase("PQ8")
                            && !quantization.equalsIgnoreCase("BQ1")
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
            if (parallel < 0 || parallel > 64) {
                throw new IllegalArgumentException("HNSW PARALLEL must be in [0, 64]: " + parallel);
            }
            if (wherePredicate != null) {
                wherePredicate = wherePredicate.trim();
                if (wherePredicate.isEmpty()) {
                    wherePredicate = null;
                } else if (wherePredicate.contains(";")
                        || wherePredicate.contains("--")
                        || wherePredicate.contains("/*")
                        || wherePredicate.contains("*/")
                        || wherePredicate.contains("\n")
                        || wherePredicate.contains("\r")) {
                    throw new IllegalArgumentException("Unsafe characters in partial index WHERE predicate");
                }
            }
        }
    }

    public static final class Builder extends AbstractVectorStoreBuilder<Builder> {
        private final JdbcTemplate jdbcTemplate;
        private String tableName = "vector_store";
        private int dimensions = 1536;
        private VectorColumnFormat columnFormat = VectorColumnFormat.FP32;
        private boolean flexibleDimension = false;
        private DistanceType distanceType = DistanceType.COSINE;
        private HnswConfig hnswConfig = HnswConfig.defaults();
        private boolean initializeSchema = false;

        private Builder(JdbcTemplate jdbcTemplate, EmbeddingModel embeddingModel) {
            super(embeddingModel);
            this.jdbcTemplate = Objects.requireNonNull(jdbcTemplate, "jdbcTemplate must not be null");
        }

        public Builder tableName(String tableName) {
            this.tableName = tableName;
            return this;
        }

        public Builder dimensions(int dimensions) {
            this.dimensions = dimensions;
            return this;
        }

        public Builder columnFormat(VectorColumnFormat columnFormat) {
            this.columnFormat = (columnFormat != null) ? columnFormat : VectorColumnFormat.FP32;
            return this;
        }

        public Builder flexibleDimension(boolean flexibleDimension) {
            this.flexibleDimension = flexibleDimension;
            return this;
        }

        public Builder distanceType(DistanceType distanceType) {
            this.distanceType = (distanceType != null) ? distanceType : DistanceType.COSINE;
            return this;
        }

        public Builder hnswConfig(HnswConfig hnswConfig) {
            this.hnswConfig = (hnswConfig != null) ? hnswConfig : HnswConfig.defaults();
            return this;
        }

        public Builder initializeSchema(boolean initializeSchema) {
            this.initializeSchema = initializeSchema;
            return this;
        }

        @Override
        public CubridVectorStore build() {
            return new CubridVectorStore(this);
        }
    }

    public static Builder builder(JdbcTemplate jdbcTemplate, EmbeddingModel embeddingModel) {
        return new Builder(jdbcTemplate, embeddingModel);
    }

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");
    private static final Pattern SAFE_JSON_KEY = Pattern.compile("^[A-Za-z_][A-Za-z0-9_.-]*$");
    private static final ObjectMapper MAPPER = new ObjectMapper();
    private static final TypeReference<Map<String, Object>> MAP_TYPE = new TypeReference<>() {};

    private final JdbcTemplate jdbcTemplate;
    private final String tableName;
    private final String indexName;
    private final int dimensions;
    private final VectorColumnFormat columnFormat;
    private final boolean flexibleDimension;
    private final DistanceType distanceType;
    private final HnswConfig hnswConfig;

    protected CubridVectorStore(Builder builder) {
        super(builder);
        this.jdbcTemplate = builder.jdbcTemplate;
        if (builder.tableName == null || !SAFE_IDENTIFIER.matcher(builder.tableName).matches()) {
            throw new IllegalArgumentException("Invalid CUBRID table name: " + builder.tableName);
        }
        if (builder.flexibleDimension) {
            if (builder.dimensions != 0
                    && (builder.dimensions < CUBRIDVector.MIN_DIM
                            || builder.dimensions > CUBRIDVector.MAX_DIM)) {
                throw new IllegalArgumentException("Invalid vector dimensions: " + builder.dimensions);
            }
        } else if (builder.dimensions < CUBRIDVector.MIN_DIM
                || builder.dimensions > CUBRIDVector.MAX_DIM) {
            throw new IllegalArgumentException("Invalid vector dimensions: " + builder.dimensions);
        }
        this.tableName = builder.tableName;
        this.indexName = "idx_" + builder.tableName + "_emb";
        this.dimensions = builder.dimensions;
        this.columnFormat =
                (builder.columnFormat != null) ? builder.columnFormat : VectorColumnFormat.FP32;
        this.flexibleDimension = builder.flexibleDimension;
        this.distanceType = (builder.distanceType != null) ? builder.distanceType : DistanceType.COSINE;
        this.hnswConfig = (builder.hnswConfig != null) ? builder.hnswConfig : HnswConfig.defaults();
        if (builder.initializeSchema) {
            initializeSchema();
        }
    }

    public CubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            boolean initializeSchema) {
        this(
                builder(jdbcTemplate, embeddingModel)
                        .tableName(tableName)
                        .dimensions(dimensions)
                        .distanceType(distanceType)
                        .hnswConfig(HnswConfig.defaults())
                        .initializeSchema(initializeSchema));
    }

    public CubridVectorStore(
            JdbcTemplate jdbcTemplate,
            EmbeddingModel embeddingModel,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            HnswConfig hnswConfig,
            boolean initializeSchema) {
        this(
                builder(jdbcTemplate, embeddingModel)
                        .tableName(tableName)
                        .dimensions(dimensions)
                        .distanceType(distanceType)
                        .hnswConfig(hnswConfig)
                        .initializeSchema(initializeSchema));
    }

    public String getTableName() {
        return tableName;
    }

    public String getIndexName() {
        return indexName;
    }

    public int getDimensions() {
        return dimensions;
    }

    public VectorColumnFormat getColumnFormat() {
        return columnFormat;
    }

    public boolean isFlexibleDimension() {
        return flexibleDimension;
    }

    private String vectorColumnDdl() {
        if (flexibleDimension) {
            return (columnFormat == VectorColumnFormat.FP32)
                    ? "VECTOR(*)"
                    : "VECTOR(*, " + columnFormat.sqlName() + ")";
        }
        return (columnFormat == VectorColumnFormat.FP32)
                ? "VECTOR(" + dimensions + ")"
                : "VECTOR(" + dimensions + ", " + columnFormat.sqlName() + ")";
    }

    private String vectorValuePlaceholder() {
        return (columnFormat == VectorColumnFormat.FP32)
                ? "?"
                : "VEC_FROM_TEXT(?, '" + columnFormat.sqlName() + "')";
    }

    public void initializeSchema() {
        String createTable =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " ("
                        + "id VARCHAR(64) PRIMARY KEY, "
                        + "content STRING, "
                        + "metadata JSON, "
                        + "embedding "
                        + vectorColumnDdl()
                        + ")";
        jdbcTemplate.execute(createTable);

        if (hnswConfig.createIndex() && !vectorIndexExists()) {
            if (flexibleDimension && dimensions <= 0) {
                // Flexible VECTOR(*) without explicit DIM defers index creation until rows exist or DIM is given.
                return;
            }
            StringBuilder createIndex = new StringBuilder();
            createIndex
                    .append("CREATE VECTOR INDEX ")
                    .append(indexName)
                    .append(" ON ")
                    .append(tableName)
                    .append(" (embedding)");
            if (hnswConfig.wherePredicate() != null) {
                createIndex.append(" WHERE ").append(hnswConfig.wherePredicate());
            }
            createIndex
                    .append(" WITH (")
                    .append("TYPE='HNSW', ")
                    .append("DISTANCE='")
                    .append(distanceType.indexMetric())
                    .append("', ")
                    .append("M=")
                    .append(hnswConfig.m())
                    .append(", ")
                    .append("EF_CONSTRUCTION=")
                    .append(hnswConfig.efConstruction())
                    .append(", ")
                    .append("QUANTIZATION='")
                    .append(hnswConfig.quantization().toUpperCase())
                    .append("', ")
                    .append("STORAGE='")
                    .append(hnswConfig.storage().toUpperCase())
                    .append('\'');
            if ((flexibleDimension || columnFormat != VectorColumnFormat.FP32) && dimensions > 0) {
                createIndex.append(", DIM=").append(dimensions);
            }
            if (hnswConfig.parallel() > 0) {
                createIndex.append(", PARALLEL=").append(hnswConfig.parallel());
            }
            createIndex.append(')');
            jdbcTemplate.execute(createIndex.toString());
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

    /** Online non-blocking concurrent rebuild (Shadow Graph + Catch-Up + Atomic Swap). */
    public void rebuildIndexConcurrently() {
        if (vectorIndexExists()) {
            jdbcTemplate.execute(
                    "ALTER VECTOR INDEX " + indexName + " ON " + tableName + " REBUILD CONCURRENTLY");
        }
    }

    /**
     * Single-SQL Dense + Sparse Hybrid RAG search fused via CUBRID native {@code VEC_RRF_SCORE}.
     * Expects a {@code SPARSEVEC(D)} column (default {@code sparse_emb}) on the store table.
     */
    public List<Document> hybridSearch(
            String query, CUBRIDSparseVector sparseQuery, int topK, int rrfK) {
        return hybridSearch(query, sparseQuery, "sparse_emb", topK, rrfK);
    }

    public List<Document> hybridSearch(
            String query,
            CUBRIDSparseVector sparseQuery,
            String sparseColumn,
            int topK,
            int rrfK) {
        Objects.requireNonNull(query, "query must not be null");
        Objects.requireNonNull(sparseQuery, "sparseQuery must not be null");
        if (sparseColumn == null || !SAFE_IDENTIFIER.matcher(sparseColumn).matches()) {
            throw new IllegalArgumentException("Invalid sparse column name: " + sparseColumn);
        }
        int effectiveTopK = Math.max(1, topK);
        int effectiveRrfK = Math.max(1, rrfK);
        int candidateLimit = Math.max(effectiveTopK * 4, 50);

        float[] queryVec = this.embeddingModel.embed(query);
        CUBRIDVector cubDense;
        try {
            cubDense = new CUBRIDVector(queryVec);
        } catch (SQLException e) {
            throw new IllegalArgumentException("Invalid query embedding vector", e);
        }

        String sql =
                "WITH dense_top AS ("
                        + "  SELECT id, ROWNUM AS d_rank FROM ("
                        + "    SELECT id FROM "
                        + tableName
                        + "    WHERE embedding IS NOT NULL"
                        + "    ORDER BY "
                        + distanceType.sqlFunction()
                        + "(embedding, ?) ASC LIMIT ?"
                        + "  )"
                        + "), sparse_top AS ("
                        + "  SELECT id, ROWNUM AS s_rank FROM ("
                        + "    SELECT id FROM "
                        + tableName
                        + "    WHERE "
                        + sparseColumn
                        + " IS NOT NULL"
                        + "    ORDER BY VEC_NEG_INNER_PRODUCT("
                        + sparseColumn
                        + ", ?) ASC LIMIT ?"
                        + "  )"
                        + "), all_ids AS ("
                        + "  SELECT id FROM dense_top UNION SELECT id FROM sparse_top"
                        + "), fused AS ("
                        + "  SELECT a.id AS id, "
                        + "         VEC_RRF_SCORE(d.d_rank, s.s_rank, ?) AS rrf_score"
                        + "  FROM all_ids a"
                        + "  LEFT JOIN dense_top d ON a.id = d.id"
                        + "  LEFT JOIN sparse_top s ON a.id = s.id"
                        + ")"
                        + "SELECT t.id, t.content, t.metadata, f.rrf_score "
                        + "FROM fused f JOIN "
                        + tableName
                        + " t ON t.id = f.id "
                        + "ORDER BY f.rrf_score DESC LIMIT ?";

        return jdbcTemplate.query(
                sql,
                ps -> {
                    ps.setObject(1, cubDense);
                    ps.setInt(2, candidateLimit);
                    ps.setObject(3, sparseQuery);
                    ps.setInt(4, candidateLimit);
                    ps.setInt(5, effectiveRrfK);
                    ps.setInt(6, effectiveTopK);
                },
                (rs, rowNum) -> {
                    double rrf = rs.getDouble("rrf_score");
                    String id = rs.getString("id");
                    String content = rs.getString("content");
                    String metaJson = rs.getString("metadata");
                    Map<String, Object> meta = new HashMap<>();
                    if (metaJson != null && !metaJson.isEmpty()) {
                        try {
                            meta.putAll(MAPPER.readValue(metaJson, MAP_TYPE));
                        } catch (Exception ignored) {
                            // keep metadata empty on parse mismatch
                        }
                    }
                    meta.put("rrf_score", rrf);
                    return Document.builder()
                            .id(id)
                            .text(content)
                            .metadata(meta)
                            .score(rrf)
                            .build();
                });
    }

    public String getIndexStatsJson() {
        return jdbcTemplate.queryForObject("SELECT VEC_INDEX_STATS(?)", String.class, indexName);
    }

    @Override
    public VectorStoreObservationContext.Builder createObservationContextBuilder(String operationName) {
        VectorStoreObservationContext.Builder ctx =
                VectorStoreObservationContext.builder("cubrid", operationName)
                        .collectionName(tableName)
                        .fieldName("embedding")
                        .similarityMetric(distanceType.indexMetric());
        if (dimensions > 0) {
            ctx.dimensions(dimensions);
        }
        return ctx;
    }

    @Override
    public void doAdd(List<Document> documents) {
        if (documents == null || documents.isEmpty()) {
            return;
        }
        List<List<Document>> batches = this.batchingStrategy.batch(documents);
        String vecExpr = vectorValuePlaceholder();
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, "
                        + vecExpr
                        + ") ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = "
                        + vecExpr;

        for (List<Document> batch : batches) {
            if (batch == null || batch.isEmpty()) {
                continue;
            }
            List<String> texts =
                    batch.stream().map(d -> (d.getText() != null) ? d.getText() : "").toList();
            List<float[]> embeddings = this.embeddingModel.embed(texts);

            jdbcTemplate.batchUpdate(
                    sql,
                    new BatchPreparedStatementSetter() {
                        @Override
                        public void setValues(PreparedStatement ps, int i) throws SQLException {
                            Document doc = batch.get(i);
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
                            return batch.size();
                        }
                    });
        }
    }

    @Override
    public void doDelete(List<String> idList) {
        if (idList == null || idList.isEmpty()) {
            return;
        }
        String placeholders = String.join(",", Collections.nCopies(idList.size(), "?"));
        jdbcTemplate.update(
                "DELETE FROM " + tableName + " WHERE id IN (" + placeholders + ")", idList.toArray());
    }

    @Override
    protected void doDelete(Filter.Expression filterExpression) {
        List<Object> params = new ArrayList<>();
        String where = buildWhereClause(filterExpression, params);
        if (where.isEmpty()) {
            jdbcTemplate.update("DELETE FROM " + tableName);
        } else {
            jdbcTemplate.update("DELETE FROM " + tableName + " WHERE " + where, params.toArray());
        }
    }

    @Override
    public List<Document> doSimilaritySearch(SearchRequest request) {
        Objects.requireNonNull(request, "SearchRequest must not be null");
        float[] queryVec = this.embeddingModel.embed(request.getQuery());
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

        double threshold = request.getSimilarityThreshold();

        return jdbcTemplate.query(
                sql.toString(),
                ps -> {
                    for (int i = 0; i < params.size(); i++) {
                        ps.setObject(i + 1, params.get(i));
                    }
                },
                (rs, rowNum) -> {
                    double dist = rs.getDouble("distance");
                    double score =
                            switch (distanceType) {
                                case COSINE -> 1.0 - dist;
                                case NEG_INNER_PRODUCT -> -dist;
                                case L2, L1 -> 1.0 / (1.0 + Math.max(0.0, dist));
                            };
                    if (threshold > 0.0 && score < threshold) {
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
                            .score(score)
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
        return buildOperand(expr, params);
    }

    private String buildOperand(Filter.Operand operand, List<Object> params) {
        if (operand == null) {
            return "";
        }
        if (operand instanceof Filter.Group group) {
            return "(" + buildOperand(group.content(), params) + ")";
        }
        if (!(operand instanceof Filter.Expression expr)) {
            throw new UnsupportedOperationException(
                    "Unsupported filter operand: " + operand.getClass().getName());
        }
        switch (expr.type()) {
            case AND:
                return "("
                        + buildOperand(expr.left(), params)
                        + " AND "
                        + buildOperand(expr.right(), params)
                        + ")";
            case OR:
                return "("
                        + buildOperand(expr.left(), params)
                        + " OR "
                        + buildOperand(expr.right(), params)
                        + ")";
            case NOT:
                return "(NOT " + buildOperand(expr.left(), params) + ")";
            case EQ:
            case NE:
            case GT:
            case GTE:
            case LT:
            case LTE: {
                Filter.Key key = (Filter.Key) expr.left();
                Filter.Value val = (Filter.Value) expr.right();
                String safeKey = validateJsonKey(key.key());
                String lhs = "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "'))";
                Object raw = val.value();
                if (raw == null) {
                    if (expr.type() == Filter.ExpressionType.EQ) {
                        return "(" + lhs + " IS NULL)";
                    } else if (expr.type() == Filter.ExpressionType.NE) {
                        return "(" + lhs + " IS NOT NULL)";
                    }
                    return "1 = 0";
                }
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
                if (raw instanceof Number num) {
                    params.add(num.doubleValue());
                    return "CAST(" + lhs + " AS DOUBLE) " + op + " ?";
                }
                params.add(raw.toString());
                return lhs + " " + op + " ?";
            }
            case IN:
            case NIN: {
                Filter.Key key = (Filter.Key) expr.left();
                Filter.Value val = (Filter.Value) expr.right();
                String safeKey = validateJsonKey(key.key());
                if (!(val.value() instanceof Collection<?> items) || items.isEmpty()) {
                    return expr.type() == Filter.ExpressionType.IN ? "1 = 0" : "1 = 1";
                }
                List<?> nonNullItems = items.stream().filter(Objects::nonNull).toList();
                if (nonNullItems.isEmpty()) {
                    return expr.type() == Filter.ExpressionType.IN ? "1 = 0" : "1 = 1";
                }
                boolean allNumeric = nonNullItems.stream().allMatch(item -> item instanceof Number);
                List<String> placeholders = new ArrayList<>(nonNullItems.size());
                for (Object item : nonNullItems) {
                    params.add(allNumeric ? ((Number) item).doubleValue() : item.toString());
                    placeholders.add("?");
                }
                String op = expr.type() == Filter.ExpressionType.IN ? "IN" : "NOT IN";
                String lhs =
                        allNumeric
                                ? "CAST(JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "')) AS DOUBLE)"
                                : "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "'))";
                return lhs + " " + op + " (" + String.join(", ", placeholders) + ")";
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
