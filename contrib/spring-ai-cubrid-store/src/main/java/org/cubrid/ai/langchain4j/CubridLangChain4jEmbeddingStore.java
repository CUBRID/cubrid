/*
 * Copyright 2016 CUBRID Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

package org.cubrid.ai.langchain4j;

import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.ObjectMapper;
import cubrid.jdbc.driver.CUBRIDVector;
import dev.langchain4j.data.document.Metadata;
import dev.langchain4j.data.embedding.Embedding;
import dev.langchain4j.data.segment.TextSegment;
import dev.langchain4j.store.embedding.EmbeddingMatch;
import dev.langchain4j.store.embedding.EmbeddingSearchRequest;
import dev.langchain4j.store.embedding.EmbeddingSearchResult;
import dev.langchain4j.store.embedding.EmbeddingStore;
import dev.langchain4j.store.embedding.filter.Filter;
import dev.langchain4j.store.embedding.filter.comparison.IsEqualTo;
import dev.langchain4j.store.embedding.filter.comparison.IsGreaterThan;
import dev.langchain4j.store.embedding.filter.comparison.IsGreaterThanOrEqualTo;
import dev.langchain4j.store.embedding.filter.comparison.IsIn;
import dev.langchain4j.store.embedding.filter.comparison.IsLessThan;
import dev.langchain4j.store.embedding.filter.comparison.IsLessThanOrEqualTo;
import dev.langchain4j.store.embedding.filter.comparison.IsNotEqualTo;
import dev.langchain4j.store.embedding.filter.comparison.IsNotIn;
import dev.langchain4j.store.embedding.filter.logical.And;
import dev.langchain4j.store.embedding.filter.logical.Not;
import dev.langchain4j.store.embedding.filter.logical.Or;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.UUID;
import java.util.regex.Pattern;
import javax.sql.DataSource;
import org.cubrid.ai.vector.CubridVectorStore;

/**
 * Official LangChain4j 1.0 {@link EmbeddingStore}{@code <TextSegment>} implementation backed by
 * CUBRID 11.5 native {@code VECTOR(N [, FP32|FP16|INT8|BINARY])} / {@code VECTOR(*)} and HNSW
 * {@code CREATE VECTOR INDEX} ({@code S_VECTOR_SCAN}).
 *
 * <p>Drop-in compatible with eGovFrame 5.1 LangChain4j RAG {@code EmbeddingStoreContentRetriever}.
 */
public class CubridLangChain4jEmbeddingStore implements EmbeddingStore<TextSegment> {

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");
    private static final Pattern SAFE_JSON_KEY = Pattern.compile("^[A-Za-z_][A-Za-z0-9_.-]*$");
    private static final ObjectMapper MAPPER = new ObjectMapper();
    private static final TypeReference<Map<String, Object>> MAP_TYPE = new TypeReference<>() {};

    private final DataSource dataSource;
    private final String tableName;
    private final String indexName;
    private final int dimensions;
    private final CubridVectorStore.VectorColumnFormat columnFormat;
    private final boolean flexibleDimension;
    private final CubridVectorStore.DistanceType distanceType;
    private final CubridVectorStore.HnswConfig hnswConfig;

    public static final class Builder {
        private final DataSource dataSource;
        private String tableName = "lc4j_vector_store";
        private int dimensions = 1536;
        private CubridVectorStore.VectorColumnFormat columnFormat =
                CubridVectorStore.VectorColumnFormat.FP32;
        private boolean flexibleDimension = false;
        private CubridVectorStore.DistanceType distanceType = CubridVectorStore.DistanceType.COSINE;
        private CubridVectorStore.HnswConfig hnswConfig = CubridVectorStore.HnswConfig.defaults();
        private boolean initializeSchema = true;

        private Builder(DataSource dataSource) {
            this.dataSource = Objects.requireNonNull(dataSource, "dataSource must not be null");
        }

        public Builder tableName(String tableName) {
            this.tableName = tableName;
            return this;
        }

        public Builder dimensions(int dimensions) {
            this.dimensions = dimensions;
            return this;
        }

        public Builder columnFormat(CubridVectorStore.VectorColumnFormat columnFormat) {
            this.columnFormat =
                    (columnFormat != null) ? columnFormat : CubridVectorStore.VectorColumnFormat.FP32;
            return this;
        }

        public Builder flexibleDimension(boolean flexibleDimension) {
            this.flexibleDimension = flexibleDimension;
            return this;
        }

        public Builder distanceType(CubridVectorStore.DistanceType distanceType) {
            this.distanceType =
                    (distanceType != null) ? distanceType : CubridVectorStore.DistanceType.COSINE;
            return this;
        }

        public Builder hnswConfig(CubridVectorStore.HnswConfig hnswConfig) {
            this.hnswConfig =
                    (hnswConfig != null) ? hnswConfig : CubridVectorStore.HnswConfig.defaults();
            return this;
        }

        public Builder initializeSchema(boolean initializeSchema) {
            this.initializeSchema = initializeSchema;
            return this;
        }

        public CubridLangChain4jEmbeddingStore build() {
            return new CubridLangChain4jEmbeddingStore(this);
        }
    }

    public static Builder builder(DataSource dataSource) {
        return new Builder(dataSource);
    }

    private CubridLangChain4jEmbeddingStore(Builder builder) {
        this.dataSource = builder.dataSource;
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
        this.columnFormat = builder.columnFormat;
        this.flexibleDimension = builder.flexibleDimension;
        this.distanceType = builder.distanceType;
        this.hnswConfig = builder.hnswConfig;
        if (builder.initializeSchema) {
            initializeSchema();
        }
    }

    public String getTableName() {
        return tableName;
    }

    public String getIndexName() {
        return indexName;
    }

    private String vectorColumnDdl() {
        if (flexibleDimension) {
            return (columnFormat == CubridVectorStore.VectorColumnFormat.FP32)
                    ? "VECTOR(*)"
                    : "VECTOR(*, " + columnFormat.sqlName() + ")";
        }
        return (columnFormat == CubridVectorStore.VectorColumnFormat.FP32)
                ? "VECTOR(" + dimensions + ")"
                : "VECTOR(" + dimensions + ", " + columnFormat.sqlName() + ")";
    }

    private String vectorValuePlaceholder() {
        return (columnFormat == CubridVectorStore.VectorColumnFormat.FP32)
                ? "?"
                : "VEC_FROM_TEXT(?, '" + columnFormat.sqlName() + "')";
    }

    public void initializeSchema() {
        String ddl =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " (id VARCHAR(64) PRIMARY KEY, content STRING, metadata JSON, embedding "
                        + vectorColumnDdl()
                        + ")";
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute(ddl);
            if (hnswConfig.createIndex() && !vectorIndexExists(conn)) {
                if (flexibleDimension && dimensions <= 0) {
                    return;
                }
                StringBuilder idxDdl = new StringBuilder();
                idxDdl.append("CREATE VECTOR INDEX ")
                        .append(indexName)
                        .append(" ON ")
                        .append(tableName)
                        .append(" (embedding)");
                if (hnswConfig.wherePredicate() != null) {
                    idxDdl.append(" WHERE ").append(hnswConfig.wherePredicate());
                }
                idxDdl.append(" WITH (")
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
                if ((flexibleDimension || columnFormat != CubridVectorStore.VectorColumnFormat.FP32)
                        && dimensions > 0) {
                    idxDdl.append(", DIM=").append(dimensions);
                }
                if (hnswConfig.parallel() > 0) {
                    idxDdl.append(", PARALLEL=").append(hnswConfig.parallel());
                }
                idxDdl.append(')');
                st.execute(idxDdl.toString());
            }
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to initialize CUBRID LangChain4j table " + tableName, e);
        }
    }

    private boolean vectorIndexExists(Connection conn) {
        try (PreparedStatement ps =
                conn.prepareStatement(
                        "SELECT COUNT(*) FROM _cub_vector_indexes WHERE LOWER(index_name) = LOWER(?)")) {
            ps.setString(1, indexName);
            try (ResultSet rs = ps.executeQuery()) {
                return rs.next() && rs.getInt(1) > 0;
            }
        } catch (SQLException ignored) {
            return false;
        }
    }

    public void rebuildIndexConcurrently() {
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            if (vectorIndexExists(conn)) {
                st.execute("ALTER VECTOR INDEX " + indexName + " ON " + tableName + " REBUILD CONCURRENTLY");
            }
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to rebuild CUBRID vector index " + indexName, e);
        }
    }

    @Override
    public String add(Embedding embedding) {
        String id = UUID.randomUUID().toString();
        add(id, embedding);
        return id;
    }

    @Override
    public void add(String id, Embedding embedding) {
        addAll(List.of(id), List.of(embedding), Collections.singletonList(null));
    }

    @Override
    public String add(Embedding embedding, TextSegment textSegment) {
        String id = UUID.randomUUID().toString();
        addAll(List.of(id), List.of(embedding), Collections.singletonList(textSegment));
        return id;
    }

    @Override
    public List<String> addAll(List<Embedding> embeddings) {
        if (embeddings == null || embeddings.isEmpty()) {
            return Collections.emptyList();
        }
        List<String> ids = generateIds(embeddings.size());
        addAll(ids, embeddings, Collections.nCopies(embeddings.size(), null));
        return ids;
    }

    @Override
    public void addAll(List<String> ids, List<Embedding> embeddings, List<TextSegment> embedded) {
        if (ids == null || ids.isEmpty()) {
            return;
        }
        if (embeddings == null || embeddings.size() != ids.size()) {
            throw new IllegalArgumentException("ids and embeddings must have identical size");
        }
        if (embedded != null && embedded.size() != ids.size()) {
            throw new IllegalArgumentException("embedded list size must match ids size");
        }

        String vecExpr = vectorValuePlaceholder();
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, "
                        + vecExpr
                        + ") ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = "
                        + vecExpr;

        try (Connection conn = dataSource.getConnection()) {
            boolean prevAuto = conn.getAutoCommit();
            conn.setAutoCommit(false);
            try (PreparedStatement ps = conn.prepareStatement(sql)) {
                for (int i = 0; i < ids.size(); i++) {
                    String id = ids.get(i);
                    Embedding emb = Objects.requireNonNull(embeddings.get(i), "embedding must not be null");
                    TextSegment seg = (embedded != null) ? embedded.get(i) : null;
                    String content = (seg != null) ? seg.text() : null;
                    String metaJson = serializeMetadata(seg);
                    CUBRIDVector vec = new CUBRIDVector(emb.vector());
                    ps.setString(1, id);
                    ps.setString(2, content);
                    ps.setString(3, metaJson);
                    ps.setObject(4, vec);
                    ps.setString(5, content);
                    ps.setString(6, metaJson);
                    ps.setObject(7, vec);
                    ps.addBatch();
                }
                ps.executeBatch();
                conn.commit();
            } catch (Exception e) {
                conn.rollback();
                throw e;
            } finally {
                conn.setAutoCommit(prevAuto);
            }
        } catch (Exception e) {
            throw new IllegalStateException("Failed to add embeddings to CUBRID table " + tableName, e);
        }
    }

    @Override
    public void remove(String id) {
        if (id == null) {
            return;
        }
        removeAll(List.of(id));
    }

    @Override
    public void removeAll(Collection<String> ids) {
        if (ids == null || ids.isEmpty()) {
            return;
        }
        String placeholders = String.join(",", Collections.nCopies(ids.size(), "?"));
        String sql = "DELETE FROM " + tableName + " WHERE id IN (" + placeholders + ")";
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            int idx = 1;
            for (String id : ids) {
                ps.setString(idx++, id);
            }
            ps.executeUpdate();
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to remove embeddings by id from " + tableName, e);
        }
    }

    @Override
    public void removeAll(Filter filter) {
        if (filter == null) {
            removeAll();
            return;
        }
        List<Object> params = new ArrayList<>();
        String where = translateFilter(filter, params);
        String sql = "DELETE FROM " + tableName + " WHERE " + where;
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            for (int i = 0; i < params.size(); i++) {
                ps.setObject(i + 1, params.get(i));
            }
            ps.executeUpdate();
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to remove embeddings by filter from " + tableName, e);
        }
    }

    @Override
    public void removeAll() {
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute("TRUNCATE TABLE " + tableName);
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to truncate CUBRID table " + tableName, e);
        }
    }

    @Override
    public EmbeddingSearchResult<TextSegment> search(EmbeddingSearchRequest request) {
        Objects.requireNonNull(request, "request must not be null");
        Objects.requireNonNull(request.queryEmbedding(), "queryEmbedding must not be null");

        List<Object> params = new ArrayList<>();
        StringBuilder sql = new StringBuilder();
        sql.append("SELECT id, content, metadata, VEC_TO_TEXT(embedding) AS emb_text, ")
                .append(distanceType.sqlFunction())
                .append("(embedding, ?) AS distance FROM ")
                .append(tableName)
                .append(" WHERE embedding IS NOT NULL");

        try {
            params.add(new CUBRIDVector(request.queryEmbedding().vector()));
        } catch (SQLException e) {
            throw new IllegalArgumentException("Invalid query embedding", e);
        }

        if (request.filter() != null) {
            sql.append(" AND (").append(translateFilter(request.filter(), params)).append(')');
        }
        sql.append(" ORDER BY distance ASC LIMIT ?");
        params.add(Math.max(1, request.maxResults()));

        List<EmbeddingMatch<TextSegment>> matches = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql.toString())) {
            for (int i = 0; i < params.size(); i++) {
                ps.setObject(i + 1, params.get(i));
            }
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    double dist = rs.getDouble("distance");
                    double score = distanceToScore(dist);
                    if (score < request.minScore()) {
                        continue;
                    }
                    String id = rs.getString("id");
                    String content = rs.getString("content");
                    String metaJson = rs.getString("metadata");
                    String embText = rs.getString("emb_text");
                    Embedding emb = parseEmbeddingText(embText);
                    TextSegment seg = (content != null) ? TextSegment.from(content, deserializeMetadata(metaJson)) : null;
                    matches.add(new EmbeddingMatch<>(score, id, emb, seg));
                }
            }
        } catch (SQLException e) {
            throw new IllegalStateException("Failed to execute CUBRID vector search on " + tableName, e);
        }
        return new EmbeddingSearchResult<>(matches);
    }

    private double distanceToScore(double dist) {
        return switch (distanceType) {
            case COSINE -> Math.max(0.0, Math.min(1.0, (2.0 - dist) / 2.0));
            case NEG_INNER_PRODUCT -> -dist;
            case L2, L1 -> 1.0 / (1.0 + Math.max(0.0, dist));
        };
    }

    private static Embedding parseEmbeddingText(String text) {
        if (text == null || text.length() < 2) {
            return null;
        }
        String trimmed = text.trim();
        if (trimmed.startsWith("[") && trimmed.endsWith("]")) {
            trimmed = trimmed.substring(1, trimmed.length() - 1).trim();
        }
        if (trimmed.isEmpty()) {
            return null;
        }
        String[] parts = trimmed.split(",");
        float[] vec = new float[parts.length];
        for (int i = 0; i < parts.length; i++) {
            vec[i] = Float.parseFloat(parts[i].trim());
        }
        return Embedding.from(vec);
    }

    private static String serializeMetadata(TextSegment seg) {
        if (seg == null || seg.metadata() == null) {
            return "{}";
        }
        try {
            return MAPPER.writeValueAsString(seg.metadata().toMap());
        } catch (Exception e) {
            throw new IllegalArgumentException("Failed to serialize TextSegment metadata", e);
        }
    }

    private static Metadata deserializeMetadata(String metaJson) {
        if (metaJson == null || metaJson.isEmpty()) {
            return new Metadata();
        }
        try {
            Map<String, Object> raw = MAPPER.readValue(metaJson, MAP_TYPE);
            Map<String, Object> safe = new HashMap<>();
            for (Map.Entry<String, Object> entry : raw.entrySet()) {
                Object v = entry.getValue();
                if (v instanceof String
                        || v instanceof Integer
                        || v instanceof Long
                        || v instanceof Float
                        || v instanceof Double
                        || v instanceof java.util.UUID) {
                    safe.put(entry.getKey(), v);
                } else if (v != null) {
                    safe.put(entry.getKey(), v.toString());
                }
            }
            return Metadata.from(safe);
        } catch (Exception ignored) {
            return new Metadata();
        }
    }

    private static String translateFilter(Filter filter, List<Object> params) {
        if (filter instanceof And and) {
            return "(" + translateFilter(and.left(), params) + " AND " + translateFilter(and.right(), params) + ")";
        }
        if (filter instanceof Or or) {
            return "(" + translateFilter(or.left(), params) + " OR " + translateFilter(or.right(), params) + ")";
        }
        if (filter instanceof Not not) {
            return "(NOT " + translateFilter(not.expression(), params) + ")";
        }
        if (filter instanceof IsEqualTo f) {
            return comparison(f.key(), "=", f.comparisonValue(), params);
        }
        if (filter instanceof IsNotEqualTo f) {
            return comparison(f.key(), "<>", f.comparisonValue(), params);
        }
        if (filter instanceof IsGreaterThan f) {
            return comparison(f.key(), ">", f.comparisonValue(), params);
        }
        if (filter instanceof IsGreaterThanOrEqualTo f) {
            return comparison(f.key(), ">=", f.comparisonValue(), params);
        }
        if (filter instanceof IsLessThan f) {
            return comparison(f.key(), "<", f.comparisonValue(), params);
        }
        if (filter instanceof IsLessThanOrEqualTo f) {
            return comparison(f.key(), "<=", f.comparisonValue(), params);
        }
        if (filter instanceof IsIn f) {
            return inClause(f.key(), "IN", f.comparisonValues(), params);
        }
        if (filter instanceof IsNotIn f) {
            return inClause(f.key(), "NOT IN", f.comparisonValues(), params);
        }
        throw new UnsupportedOperationException("Unsupported LangChain4j filter: " + filter.getClass().getName());
    }

    private static String comparison(String key, String op, Object value, List<Object> params) {
        String safeKey = validateJsonKey(key);
        String lhs = "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "'))";
        if (value == null) {
            if ("=".equals(op)) {
                return "(" + lhs + " IS NULL)";
            }
            if ("<>".equals(op)) {
                return "(" + lhs + " IS NOT NULL)";
            }
            return "1 = 0";
        }
        if (value instanceof Number num) {
            params.add(num.doubleValue());
            return "CAST(" + lhs + " AS DOUBLE) " + op + " ?";
        }
        params.add(value.toString());
        return lhs + " " + op + " ?";
    }

    private static String inClause(String key, String op, Collection<?> values, List<Object> params) {
        String safeKey = validateJsonKey(key);
        if (values == null || values.isEmpty()) {
            return "IN".equals(op) ? "1 = 0" : "1 = 1";
        }
        List<?> nonNullValues = values.stream().filter(Objects::nonNull).toList();
        if (nonNullValues.isEmpty()) {
            return "IN".equals(op) ? "1 = 0" : "1 = 1";
        }
        boolean allNumeric = nonNullValues.stream().allMatch(v -> v instanceof Number);
        List<String> ph = new ArrayList<>(nonNullValues.size());
        for (Object v : nonNullValues) {
            params.add(allNumeric ? ((Number) v).doubleValue() : v.toString());
            ph.add("?");
        }
        String lhs =
                allNumeric
                        ? "CAST(JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "')) AS DOUBLE)"
                        : "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$." + safeKey + "'))";
        return lhs + " " + op + " (" + String.join(", ", ph) + ")";
    }

    private static String validateJsonKey(String key) {
        if (key == null || !SAFE_JSON_KEY.matcher(key).matches()) {
            throw new IllegalArgumentException("Invalid metadata filter key: " + key);
        }
        return key;
    }
}
