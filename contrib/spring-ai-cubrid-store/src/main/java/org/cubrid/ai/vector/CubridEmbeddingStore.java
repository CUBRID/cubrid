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

import cubrid.jdbc.driver.CUBRIDSparseVector;
import cubrid.jdbc.driver.CUBRIDVector;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.UUID;
import java.util.regex.Pattern;
import javax.sql.DataSource;

/**
 * Lightweight JDBC-native Embedding Store compatible with LangChain4j / eGovFrame 5.0 RAG pipelines
 * running on CUBRID 11.5 {@code VECTOR(N)} + HNSW {@code CREATE VECTOR INDEX} ({@code S_VECTOR_SCAN}).
 * Has zero external framework dependencies at runtime (requires only JDK 21 + CUBRID JDBC).
 */
public class CubridEmbeddingStore {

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

    public static final class Entry {
        private final String id;
        private final float[] embedding;
        private final String content;
        private final String metadataJson;

        public Entry(String id, float[] embedding, String content, String metadataJson) {
            this.id = id;
            this.embedding = embedding;
            this.content = content;
            this.metadataJson = metadataJson;
        }

        public String id() { return id; }
        public float[] embedding() { return embedding; }
        public String content() { return content; }
        public String metadataJson() { return metadataJson; }
    }

    public static final class Match {
        private final String id;
        private final String text;
        private final String metadataJson;
        private final double score;
        private final double distance;

        public Match(String id, String text, String metadataJson, double score, double distance) {
            this.id = id;
            this.text = text;
            this.metadataJson = metadataJson;
            this.score = score;
            this.distance = distance;
        }

        public String id() { return id; }
        public String text() { return text; }
        public String metadataJson() { return metadataJson; }
        public double score() { return score; }
        public double distance() { return distance; }

        @Override
        public String toString() {
            return "Match{id='" + id + "', score=" + score + ", distance=" + distance + ", text='" + text + "'}";
        }
    }

    private static final Pattern SAFE_IDENTIFIER = Pattern.compile("^[A-Za-z_][A-Za-z0-9_]*$");
    private static final Pattern SAFE_JSON_KEY = Pattern.compile("^[A-Za-z_][A-Za-z0-9_.-]*$");

    private final DataSource dataSource;
    private final String tableName;
    private final String indexName;
    private final int dimensions;
    private final DistanceType distanceType;
    private final int hnswM;
    private final int hnswEfConstruction;
    private final String quantization;
    private final String storage;
    private final int parallel;
    private final String wherePredicate;

    public CubridEmbeddingStore(DataSource dataSource, String tableName, int dimensions) {
        this(dataSource, tableName, dimensions, DistanceType.COSINE, 16, 64, "INT8", "AUX_TABLE", 0, null);
    }

    public CubridEmbeddingStore(
            DataSource dataSource,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            int hnswM,
            int hnswEfConstruction,
            String quantization) {
        this(dataSource, tableName, dimensions, distanceType, hnswM, hnswEfConstruction, quantization, "AUX_TABLE", 0, null);
    }

    public CubridEmbeddingStore(
            DataSource dataSource,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            int hnswM,
            int hnswEfConstruction,
            String quantization,
            String storage) {
        this(dataSource, tableName, dimensions, distanceType, hnswM, hnswEfConstruction, quantization, storage, 0, null);
    }

    public CubridEmbeddingStore(
            DataSource dataSource,
            String tableName,
            int dimensions,
            DistanceType distanceType,
            int hnswM,
            int hnswEfConstruction,
            String quantization,
            String storage,
            int parallel,
            String wherePredicate) {
        this.dataSource = Objects.requireNonNull(dataSource, "dataSource must not be null");
        if (tableName == null || !SAFE_IDENTIFIER.matcher(tableName).matches()) {
            throw new IllegalArgumentException("Invalid table name: " + tableName);
        }
        if (dimensions < CUBRIDVector.MIN_DIM || dimensions > CUBRIDVector.MAX_DIM) {
            throw new IllegalArgumentException("Invalid vector dimensions: " + dimensions);
        }
        this.tableName = tableName;
        this.indexName = "idx_" + tableName + "_emb";
        this.dimensions = dimensions;
        this.distanceType = (distanceType != null) ? distanceType : DistanceType.COSINE;
        this.hnswM = hnswM;
        this.hnswEfConstruction = hnswEfConstruction;
        String qNorm = (quantization != null) ? quantization.trim().toUpperCase() : "INT8";
        if (!"INT8".equals(qNorm) && !"FP16".equals(qNorm) && !"PQ8".equals(qNorm)
                && !"BQ1".equals(qNorm) && !"NONE".equals(qNorm) && !"FP32".equals(qNorm)) {
            throw new IllegalArgumentException("Unsupported HNSW quantization: " + quantization);
        }
        this.quantization = qNorm;
        String stNorm = (storage != null && !storage.trim().isEmpty()) ? storage.trim().toUpperCase() : "AUX_TABLE";
        if (!"AUX_TABLE".equals(stNorm) && !"DIRECT_PAGE".equals(stNorm)) {
            throw new IllegalArgumentException("Unsupported HNSW storage backend: " + storage);
        }
        this.storage = stNorm;
        if (parallel < 0 || parallel > 64) {
            throw new IllegalArgumentException("HNSW PARALLEL must be in [0, 64]: " + parallel);
        }
        this.parallel = parallel;
        if (wherePredicate != null && !wherePredicate.trim().isEmpty()) {
            String wp = wherePredicate.trim();
            if (wp.contains(";") || wp.contains("--") || wp.contains("/*") || wp.contains("*/") || wp.contains("//")) {
                throw new IllegalArgumentException("Unsafe characters in partial index WHERE predicate");
            }
            this.wherePredicate = wp;
        } else {
            this.wherePredicate = null;
        }
    }

    public String getTableName() {
        return tableName;
    }

    public String getIndexName() {
        return indexName;
    }

    /** Creates table and HNSW vector index idempotently. */
    public void createTableIfNotExists() throws SQLException {
        String ddl =
                "CREATE TABLE IF NOT EXISTS "
                        + tableName
                        + " (id VARCHAR(64) PRIMARY KEY, content STRING, metadata JSON, embedding VECTOR("
                        + dimensions
                        + "))";
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute(ddl);
            if (!vectorIndexExists(conn)) {
                StringBuilder idxDdl = new StringBuilder();
                idxDdl.append("CREATE VECTOR INDEX ")
                        .append(indexName)
                        .append(" ON ")
                        .append(tableName)
                        .append(" (embedding)");
                if (wherePredicate != null) {
                    idxDdl.append(" WHERE ").append(wherePredicate);
                }
                idxDdl.append(" WITH (")
                        .append("TYPE='HNSW', ")
                        .append("DISTANCE='")
                        .append(distanceType.indexMetric())
                        .append("', ")
                        .append("M=")
                        .append(hnswM)
                        .append(", ")
                        .append("EF_CONSTRUCTION=")
                        .append(hnswEfConstruction)
                        .append(", ")
                        .append("QUANTIZATION='")
                        .append(quantization)
                        .append("', ")
                        .append("STORAGE='")
                        .append(storage)
                        .append('\'');
                if (parallel > 0) {
                    idxDdl.append(", PARALLEL=").append(parallel);
                }
                idxDdl.append(')');
                st.execute(idxDdl.toString());
            }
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

    public String add(float[] embedding, String content, String metadataJson) throws SQLException {
        String id = UUID.randomUUID().toString();
        add(id, embedding, content, metadataJson);
        return id;
    }

    public void add(String id, float[] embedding, String content, String metadataJson) throws SQLException {
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, ?) "
                        + "ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = ?";
        String safeMeta = (metadataJson != null) ? metadataJson : "{}";
        CUBRIDVector vec = new CUBRIDVector(embedding);
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setString(1, id);
            ps.setString(2, content);
            ps.setString(3, safeMeta);
            ps.setObject(4, vec);
            ps.setString(5, content);
            ps.setString(6, safeMeta);
            ps.setObject(7, vec);
            ps.executeUpdate();
        }
    }

    public void addAll(List<Entry> entries) throws SQLException {
        if (entries == null || entries.isEmpty()) {
            return;
        }
        String sql =
                "INSERT INTO "
                        + tableName
                        + " (id, content, metadata, embedding) VALUES (?, ?, ?, ?) "
                        + "ON DUPLICATE KEY UPDATE content = ?, metadata = ?, embedding = ?";
        try (Connection conn = dataSource.getConnection()) {
            boolean prevAuto = conn.getAutoCommit();
            conn.setAutoCommit(false);
            try (PreparedStatement ps = conn.prepareStatement(sql)) {
                for (Entry e : entries) {
                    String id = (e.id() != null && !e.id().isEmpty()) ? e.id() : UUID.randomUUID().toString();
                    String safeMeta = (e.metadataJson() != null) ? e.metadataJson() : "{}";
                    CUBRIDVector vec = new CUBRIDVector(e.embedding());
                    ps.setString(1, id);
                    ps.setString(2, e.content());
                    ps.setString(3, safeMeta);
                    ps.setObject(4, vec);
                    ps.setString(5, e.content());
                    ps.setString(6, safeMeta);
                    ps.setObject(7, vec);
                    ps.addBatch();
                }
                ps.executeBatch();
                conn.commit();
            } catch (Throwable ex) {
                try {
                    conn.rollback();
                } catch (SQLException rbEx) {
                    ex.addSuppressed(rbEx);
                }
                if (ex instanceof SQLException) {
                    throw (SQLException) ex;
                }
                if (ex instanceof RuntimeException) {
                    throw (RuntimeException) ex;
                }
                if (ex instanceof Error) {
                    throw (Error) ex;
                }
                throw new SQLException("Batch insert failed", ex);
            } finally {
                conn.setAutoCommit(prevAuto);
            }
        }
    }

    public void remove(String id) throws SQLException {
        removeAll(Collections.singletonList(id));
    }

    public void removeAll(Collection<String> ids) throws SQLException {
        if (ids == null || ids.isEmpty()) {
            return;
        }
        String placeholders = String.join(",", Collections.nCopies(ids.size(), "?"));
        String sql = "DELETE FROM " + tableName + " WHERE id IN (" + placeholders + ")";
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            int i = 1;
            for (String id : ids) {
                ps.setString(i++, id);
            }
            ps.executeUpdate();
        }
    }

    public void truncate() throws SQLException {
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute("TRUNCATE TABLE " + tableName);
        }
    }

    public void rebuildIndex() throws SQLException {
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute("ALTER VECTOR INDEX " + indexName + " ON " + tableName + " REBUILD");
        }
    }

    /** Online non-blocking concurrent rebuild (Phase 4 WP-16). */
    public void rebuildIndexConcurrently() throws SQLException {
        try (Connection conn = dataSource.getConnection();
                Statement st = conn.createStatement()) {
            st.execute("ALTER VECTOR INDEX " + indexName + " ON " + tableName + " REBUILD CONCURRENTLY");
        }
    }

    /** Single-SQL Dense + Sparse Hybrid search fused via native {@code VEC_RRF_SCORE}. */
    public List<Match> hybridFindRelevant(
            float[] denseQuery,
            CUBRIDSparseVector sparseQuery,
            String sparseColumn,
            int maxResults,
            int rrfK)
            throws SQLException {
        Objects.requireNonNull(sparseQuery, "sparseQuery must not be null");
        if (sparseColumn == null || !SAFE_IDENTIFIER.matcher(sparseColumn).matches()) {
            throw new IllegalArgumentException("Invalid sparse column name: " + sparseColumn);
        }
        int effectiveTopK = Math.max(1, maxResults);
        int effectiveRrfK = Math.max(1, rrfK);
        int candidateLimit = Math.max(effectiveTopK * 4, 50);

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
                        + "  SELECT a.id, "
                        + "         VEC_RRF_SCORE(d.d_rank, s.s_rank, ?) AS rrf_score"
                        + "  FROM all_ids a"
                        + "  LEFT JOIN dense_top d ON d.id = a.id"
                        + "  LEFT JOIN sparse_top s ON s.id = a.id"
                        + ")"
                        + "SELECT t.id, t.content, t.metadata, f.rrf_score "
                        + "FROM fused f JOIN "
                        + tableName
                        + " t ON t.id = f.id "
                        + "ORDER BY f.rrf_score DESC LIMIT ?";

        List<Match> results = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setObject(1, new CUBRIDVector(denseQuery));
            ps.setInt(2, candidateLimit);
            ps.setObject(3, sparseQuery);
            ps.setInt(4, candidateLimit);
            ps.setInt(5, effectiveRrfK);
            ps.setInt(6, effectiveTopK);
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    double rrf = rs.getDouble("rrf_score");
                    results.add(
                            new Match(
                                    rs.getString("id"),
                                    rs.getString("content"),
                                    rs.getString("metadata"),
                                    rrf,
                                    -rrf));
                }
            }
        }
        return results;
    }

    public String getIndexStatsJson() throws SQLException {
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement("SELECT VEC_INDEX_STATS(?)")) {
            ps.setString(1, indexName);
            try (ResultSet rs = ps.executeQuery()) {
                return rs.next() ? rs.getString(1) : null;
            }
        }
    }

    public List<Match> findRelevant(float[] queryEmbedding, int maxResults, double minScore)
            throws SQLException {
        return findRelevant(queryEmbedding, maxResults, minScore, null);
    }

    public List<Match> findRelevant(
            float[] queryEmbedding,
            int maxResults,
            double minScore,
            Map<String, Object> metadataEqualsFilter)
            throws SQLException {
        List<Object> params = new ArrayList<>();
        params.add(new CUBRIDVector(queryEmbedding));

        StringBuilder sql = new StringBuilder();
        sql.append("SELECT id, content, metadata, ")
                .append(distanceType.sqlFunction())
                .append("(embedding, ?) AS dist FROM ")
                .append(tableName)
                .append(" WHERE embedding IS NOT NULL");

        if (metadataEqualsFilter != null && !metadataEqualsFilter.isEmpty()) {
            for (Map.Entry<String, Object> entry : metadataEqualsFilter.entrySet()) {
                String k = entry.getKey();
                if (k == null || !SAFE_JSON_KEY.matcher(k).matches()) {
                    throw new IllegalArgumentException("Invalid metadata filter key: " + k);
                }
                sql.append(" AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.").append(k).append("')) = ?");
                params.add(entry.getValue());
            }
        }

        sql.append(" ORDER BY dist ASC LIMIT ?");
        params.add(maxResults);

        List<Match> results = new ArrayList<>();
        try (Connection conn = dataSource.getConnection();
                PreparedStatement ps = conn.prepareStatement(sql.toString())) {
            for (int i = 0; i < params.size(); i++) {
                ps.setObject(i + 1, params.get(i));
            }
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    double dist = rs.getDouble("dist");
                    double score = (distanceType == DistanceType.COSINE) ? (1.0 - dist) : (-dist);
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
