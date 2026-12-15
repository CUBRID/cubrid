import cubrid.jdbc.driver.CUBRIDVector;
import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Random;
import java.util.Set;

/**
 * Phase 3 Live E2E Verification:
 *  1) QUANTIZATION='FP16', 'INT8', 'FP32' catalog registration (1=FP16, 2=INT8, 0=FP32)
 *  2) FP16 128D + 1536D OOS S_VECTOR_SCAN recall & SHOW TRACE verification
 *  3) Heavy DELETE (70%) + UPDATE tombstone accumulation -> ALTER VECTOR INDEX ... REBUILD
 *     - Verify ROLLBACK of REBUILD restores pre-rebuild graph cleanly & queries succeed
 *     - Verify COMMIT of REBUILD purges all tombstones from __cub_vec_*_graph
 *  4) Standard ALTER INDEX ... ON ... COMPACT syntax on INT8 HNSW index
 */
public class Phase3Fp16AndRebuildTest {

    private static float[] randomUnitClustered(Random rng, float[] center, float noise) {
        int dim = center.length;
        float[] v = new float[dim];
        double n2 = 0.0;
        for (int i = 0; i < dim; i++) {
            v[i] = center[i] + (float) (rng.nextGaussian() * noise);
            n2 += v[i] * v[i];
        }
        double inv = 1.0 / Math.sqrt(n2);
        for (int i = 0; i < dim; i++) {
            v[i] = (float) (v[i] * inv);
        }
        return v;
    }

    private static String getGraphTableName(Connection conn, String indexName) throws SQLException {
        try (PreparedStatement ps =
                conn.prepareStatement(
                        "SELECT graph_table, quantization FROM _cub_vector_indexes WHERE LOWER(index_name) = LOWER(?)")) {
            ps.setString(1, indexName);
            try (ResultSet rs = ps.executeQuery()) {
                if (!rs.next()) {
                    throw new AssertionError("Index not found in _cub_vector_indexes: " + indexName);
                }
                return rs.getString(1);
            }
        }
    }

    private static int getCatalogQuantization(Connection conn, String indexName) throws SQLException {
        try (PreparedStatement ps =
                conn.prepareStatement(
                        "SELECT quantization FROM _cub_vector_indexes WHERE LOWER(index_name) = LOWER(?)")) {
            ps.setString(1, indexName);
            try (ResultSet rs = ps.executeQuery()) {
                if (!rs.next()) {
                    throw new AssertionError("Index not found: " + indexName);
                }
                return rs.getInt(1);
            }
        }
    }

    private static int countTableRows(Connection conn, String tableName) throws SQLException {
        try (Statement st = conn.createStatement();
                ResultSet rs = st.executeQuery("SELECT COUNT(*) FROM " + tableName)) {
            return rs.next() ? rs.getInt(1) : 0;
        }
    }

    private static String querySingleString(Connection conn, String sql) throws SQLException {
        try (Statement st = conn.createStatement();
                ResultSet rs = st.executeQuery(sql)) {
            if (!rs.next()) {
                throw new AssertionError("Expected 1 row from: " + sql);
            }
            return rs.getString(1);
        }
    }

    private static List<Integer> queryTopK(Connection conn, String table, float[] q, int k, boolean checkTrace)
            throws SQLException {
        if (checkTrace) {
            try (Statement st = conn.createStatement()) {
                st.execute("SET TRACE ON OUTPUT TEXT");
            }
        }
        List<Integer> ids = new ArrayList<>();
        String sql = "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM " + table + " ORDER BY d ASC LIMIT ?";
        try (PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setObject(1, new CUBRIDVector(q));
            ps.setInt(2, k);
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    ids.add(rs.getInt(1));
                }
            }
        }
        if (checkTrace) {
            StringBuilder trace = new StringBuilder();
            try (Statement st = conn.createStatement();
                    ResultSet rs = st.executeQuery("SHOW TRACE")) {
                while (rs.next()) {
                    trace.append(rs.getString(1)).append('\n');
                }
            }
            try (Statement st = conn.createStatement()) {
                st.execute("SET TRACE OFF");
            }
            if (!trace.toString().contains("(vector ")) {
                throw new AssertionError("Expected S_VECTOR_SCAN in SHOW TRACE, got:\n" + trace);
            }
        }
        return ids;
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            System.err.println("Usage: Phase3Fp16AndRebuildTest <jdbc_url>");
            System.exit(2);
        }
        String url = args[0];
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");

        try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
            conn.setAutoCommit(true);

            System.out.println("=== [1/4] FP16 (128D) & INT8 (128D) & FP16 OOS (1536D) Creation & Quantization Codes ===");
            try (Statement st = conn.createStatement()) {
                st.execute("CREATE TABLE p3_fp16 (id INT PRIMARY KEY, emb VECTOR(128))");
                st.execute("CREATE TABLE p3_int8 (id INT PRIMARY KEY, emb VECTOR(128))");
                st.execute("CREATE TABLE p3_oos1536 (id INT PRIMARY KEY, emb VECTOR(1536))");
            }

            Random rng = new Random(2026);
            int numCentroids = 8;
            float[][] centroids128 = new float[numCentroids][128];
            for (int c = 0; c < numCentroids; c++) {
                double n2 = 0.0;
                for (int j = 0; j < 128; j++) {
                    centroids128[c][j] = (float) rng.nextGaussian();
                    n2 += centroids128[c][j] * centroids128[c][j];
                }
                double inv = 1.0 / Math.sqrt(n2);
                for (int j = 0; j < 128; j++) {
                    centroids128[c][j] = (float) (centroids128[c][j] * inv);
                }
            }

            int N = 200;
            float[][] vecs = new float[N][];
            try (PreparedStatement ps1 = conn.prepareStatement("INSERT INTO p3_fp16 VALUES (?, ?)");
                    PreparedStatement ps2 = conn.prepareStatement("INSERT INTO p3_int8 VALUES (?, ?)")) {
                for (int i = 0; i < N; i++) {
                    vecs[i] = randomUnitClustered(rng, centroids128[i % numCentroids], 0.04f);
                    CUBRIDVector cv = new CUBRIDVector(vecs[i]);
                    ps1.setInt(1, i);
                    ps1.setObject(2, cv);
                    ps1.addBatch();
                    ps2.setInt(1, i);
                    ps2.setObject(2, cv);
                    ps2.addBatch();
                }
                ps1.executeBatch();
                ps2.executeBatch();
            }

            // 1536D OOS rows
            float[] base1536 = new float[1536];
            base1536[0] = 1.0f;
            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO p3_oos1536 VALUES (?, ?)")) {
                for (int i = 0; i < 40; i++) {
                    float[] v = new float[1536];
                    v[i % 16] = 1.0f;
                    v[(i + 1) % 16] = (i / 16) * 0.05f;
                    double n2 = 0.0;
                    for (float x : v) n2 += x * x;
                    double inv = 1.0 / Math.sqrt(n2);
                    for (int j = 0; j < 1536; j++) v[j] = (float) (v[j] * inv);
                    ps.setInt(1, i);
                    ps.setObject(2, new CUBRIDVector(v));
                    ps.addBatch();
                }
                ps.executeBatch();
            }

            try (Statement st = conn.createStatement()) {
                st.execute("CREATE VECTOR INDEX idx_p3_fp16 ON p3_fp16 (emb) WITH (TYPE='HNSW', DISTANCE='COSINE', M=16, EF_CONSTRUCTION=64, QUANTIZATION='FP16')");
                st.execute("CREATE VECTOR INDEX idx_p3_int8 ON p3_int8 (emb) WITH (TYPE='HNSW', DISTANCE='COSINE', M=16, EF_CONSTRUCTION=64, QUANTIZATION='INT8')");
                st.execute("CREATE VECTOR INDEX idx_p3_oos1536 ON p3_oos1536 (emb) WITH (TYPE='HNSW', DISTANCE='COSINE', M=16, EF_CONSTRUCTION=64, QUANTIZATION='FP16')");
            }

            int qFp16 = getCatalogQuantization(conn, "idx_p3_fp16");
            int qInt8 = getCatalogQuantization(conn, "idx_p3_int8");
            if (qFp16 != 1 || qInt8 != 2) {
                throw new AssertionError("Expected quantization codes FP16=1, INT8=2, got FP16=" + qFp16 + ", INT8=" + qInt8);
            }
            System.out.println("  OK: Catalog quantization codes verified (FP16=1, INT8=2).");

            // Verify live VEC_INDEX_STATS() (0-arg global + 1-arg per-index + missing index)
            String globalStats = querySingleString(conn, "SELECT VEC_INDEX_STATS()");
            System.out.println("  [VEC_INDEX_STATS() GLOBAL] " + globalStats);
            if (!globalStats.contains("\"registered_indexes\":3") || !globalStats.contains("\"simd_isa\"")) {
                throw new AssertionError("Unexpected global VEC_INDEX_STATS(): " + globalStats);
            }
            String fp16StatsInit = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_p3_fp16')");
            System.out.println("  [VEC_INDEX_STATS('idx_p3_fp16') INIT] " + fp16StatsInit);
            if (!fp16StatsInit.contains("\"found\":true")
                    || !fp16StatsInit.contains("\"quantization\":\"FP16\"")
                    || !fp16StatsInit.contains("\"live_nodes\":200")
                    || !fp16StatsInit.contains("\"tombstone_nodes\":0")
                    || !fp16StatsInit.contains("\"recommend_rebuild\":false")) {
                throw new AssertionError("Unexpected initial FP16 stats: " + fp16StatsInit);
            }
            String missingStats = querySingleString(conn, "SELECT VEC_INDEX_STATS('no_such_vec_idx')");
            if (!missingStats.contains("\"found\":false")) {
                throw new AssertionError("Expected found:false for missing index, got: " + missingStats);
            }

            System.out.println("=== [2/4] FP16 (128D + 1536D OOS) & INT8 S_VECTOR_SCAN Recall Verification ===");
            List<Integer> fp16Top = queryTopK(conn, "p3_fp16", vecs[0], 10, true);
            List<Integer> int8Top = queryTopK(conn, "p3_int8", vecs[0], 10, true);
            List<Integer> oosTop = queryTopK(conn, "p3_oos1536", base1536, 5, true);
            if (fp16Top.size() != 10 || fp16Top.get(0) != 0) {
                throw new AssertionError("FP16 top hit mismatch: " + fp16Top);
            }
            if (int8Top.size() != 10 || int8Top.get(0) != 0) {
                throw new AssertionError("INT8 top hit mismatch: " + int8Top);
            }
            if (oosTop.size() != 5 || oosTop.get(0) != 0) {
                throw new AssertionError("FP16 1536D OOS top hit mismatch: " + oosTop);
            }
            System.out.println("  OK: FP16 128D #1=" + fp16Top.get(0) + ", INT8 128D #1=" + int8Top.get(0)
                    + ", FP16 1536D OOS #1=" + oosTop.get(0) + " (all via S_VECTOR_SCAN).");

            System.out.println("=== [3/4] Heavy Churn (70% DELETE + UPDATE) -> ALTER VECTOR INDEX REBUILD (Rollback + Commit) ===");
            String fp16Graph = getGraphTableName(conn, "idx_p3_fp16");
            int graphInitial = countTableRows(conn, fp16Graph);

            // Delete 140 rows (ids 60..199) and update 20 rows (ids 0..19) -> creates 160 tombstones!
            try (Statement st = conn.createStatement()) {
                st.executeUpdate("DELETE FROM p3_fp16 WHERE id >= 60");
            }
            try (PreparedStatement ps = conn.prepareStatement("UPDATE p3_fp16 SET emb = ? WHERE id = ?")) {
                for (int i = 0; i < 20; i++) {
                    vecs[i] = randomUnitClustered(rng, centroids128[i % numCentroids], 0.03f);
                    ps.setObject(1, new CUBRIDVector(vecs[i]));
                    ps.setInt(2, i);
                    ps.addBatch();
                }
                ps.executeBatch();
            }
            int graphBeforeRebuild = countTableRows(conn, fp16Graph);
            System.out.printf("  Graph rows: initial=%d -> after 70%% DELETE + 20 UPDATE=%d (60 live rows)%n",
                    graphInitial, graphBeforeRebuild);
            if (graphBeforeRebuild <= graphInitial) {
                throw new AssertionError("Expected tombstone growth after updates before rebuild!");
            }

            // VEC_INDEX_STATS must detect heavy tombstone accumulation and set recommend_rebuild=true!
            String preRebuildStats = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_p3_fp16')");
            System.out.println("  [VEC_INDEX_STATS PRE-REBUILD] " + preRebuildStats);
            String recRebuildJson = querySingleString(
                    conn, "SELECT JSON_EXTRACT(VEC_INDEX_STATS('idx_p3_fp16'), '$.recommend_rebuild')");
            if (!preRebuildStats.contains("\"live_nodes\":60")
                    || !preRebuildStats.contains("\"tombstone_nodes\":160")
                    || !preRebuildStats.contains("\"recommend_rebuild\":true")
                    || !"true".equalsIgnoreCase(recRebuildJson)) {
                throw new AssertionError("Expected recommend_rebuild=true with 160 tombstones, got: "
                        + preRebuildStats + " (JSON_EXTRACT=" + recRebuildJson + ")");
            }

            // 3a: Transactional ROLLBACK of ALTER VECTOR INDEX ... REBUILD
            conn.setAutoCommit(false);
            try (Statement st = conn.createStatement()) {
                st.execute("ALTER VECTOR INDEX idx_p3_fp16 ON p3_fp16 REBUILD");
            }
            int graphMidTx = countTableRows(conn, fp16Graph);
            if (graphMidTx >= graphBeforeRebuild) {
                throw new AssertionError("Expected compacted graph inside tx before rollback: " + graphMidTx);
            }
            conn.rollback();
            conn.setAutoCommit(true);

            int graphAfterRollback = countTableRows(conn, fp16Graph);
            if (graphAfterRollback != graphBeforeRebuild) {
                throw new AssertionError("ROLLBACK of REBUILD did not restore graph rows: expected "
                        + graphBeforeRebuild + ", got " + graphAfterRollback);
            }
            List<Integer> postRollbackTop = queryTopK(conn, "p3_fp16", vecs[0], 10, true);
            if (postRollbackTop.size() != 10 || postRollbackTop.get(0) != 0) {
                throw new AssertionError("Post-rollback query failed: " + postRollbackTop);
            }
            System.out.printf("  OK: REBUILD + ROLLBACK restored graph rows (%d) and invalidated cache cleanly.%n",
                    graphAfterRollback);

            // 3b: Committed ALTER VECTOR INDEX ... REBUILD -> compacts all tombstones!
            try (Statement st = conn.createStatement()) {
                st.execute("ALTER VECTOR INDEX idx_p3_fp16 ON p3_fp16 REBUILD");
            }
            int graphAfterRebuild = countTableRows(conn, fp16Graph);
            System.out.printf("  OK: Committed ALTER VECTOR INDEX REBUILD compacted graph rows: %d -> %d (%.1f%% reduction)%n",
                    graphBeforeRebuild, graphAfterRebuild,
                    100.0 * (graphBeforeRebuild - graphAfterRebuild) / (double) graphBeforeRebuild);
            if (graphAfterRebuild > 90 || graphAfterRebuild < 60) {
                throw new AssertionError("Unexpected post-rebuild graph row count for 60 live rows: " + graphAfterRebuild);
            }

            // Post-REBUILD VEC_INDEX_STATS must report 0 tombstones and recommend_rebuild=false!
            String postRebuildStats = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_p3_fp16')");
            System.out.println("  [VEC_INDEX_STATS POST-REBUILD] " + postRebuildStats);
            if (!postRebuildStats.contains("\"live_nodes\":60")
                    || !postRebuildStats.contains("\"tombstone_nodes\":0")
                    || !postRebuildStats.contains("\"recommend_rebuild\":false")) {
                throw new AssertionError("Expected 0 tombstones after REBUILD, got: " + postRebuildStats);
            }

            List<Integer> postRebuildTop = queryTopK(conn, "p3_fp16", vecs[0], 10, true);
            Set<Integer> uniqueIds = new HashSet<>(postRebuildTop);
            if (postRebuildTop.size() != 10 || uniqueIds.size() != 10 || postRebuildTop.get(0) != 0) {
                throw new AssertionError("Post-rebuild top-10 invalid: " + postRebuildTop);
            }
            for (int id : postRebuildTop) {
                if (id >= 60) {
                    throw new AssertionError("Deleted row leaked after rebuild: " + id);
                }
            }
            System.out.println("  OK: Post-rebuild S_VECTOR_SCAN returned exact 10 live rows (#1=" + postRebuildTop.get(0) + ").");

            System.out.println("=== [4/4] Standard ALTER INDEX ... ON ... COMPACT on INT8 HNSW Index ===");
            String int8Graph = getGraphTableName(conn, "idx_p3_int8");
            try (Statement st = conn.createStatement()) {
                st.executeUpdate("DELETE FROM p3_int8 WHERE id >= 50");
            }
            int int8Before = countTableRows(conn, int8Graph);
            try (Statement st = conn.createStatement()) {
                st.execute("ALTER INDEX idx_p3_int8 ON p3_int8 COMPACT");
            }
            int int8After = countTableRows(conn, int8Graph);
            System.out.printf("  OK: ALTER INDEX COMPACT compacted INT8 graph rows: %d -> %d%n", int8Before, int8After);
            if (int8After >= int8Before || int8After < 50) {
                throw new AssertionError("INT8 compaction count unexpected: before=" + int8Before + ", after=" + int8After);
            }
            List<Integer> int8AfterTop = queryTopK(conn, "p3_int8", vecs[5], 10, true);
            if (int8AfterTop.size() != 10) {
                throw new AssertionError("Expected 10 rows after INT8 compact, got " + int8AfterTop.size());
            }

            try (Statement st = conn.createStatement()) {
                st.execute("DROP TABLE p3_fp16");
                st.execute("DROP TABLE p3_int8");
                st.execute("DROP TABLE p3_oos1536");
            }
        }

        System.out.println("=== ALL PHASE 3 FP16 & REBUILD/COMPACT LIVE E2E TESTS PASSED ===");
    }
}
