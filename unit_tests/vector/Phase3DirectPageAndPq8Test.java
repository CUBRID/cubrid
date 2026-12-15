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
 * Phase 3 Live E2E Verification for:
 *  - DirectPageVectorStore (v2, STORAGE='DIRECT_PAGE', O(1) NodeSlotDirectory + Page-Sorted Batch Read)
 *  - Product Quantization (QUANTIZATION='PQ8', 16x compression on 128D & 64x compression on 1536D OOS)
 *  - Full DML + ALTER VECTOR INDEX ... REBUILD + VEC_INDEX_STATS() introspection
 *  - Cold Restart (vector_cache_size=0) verifying DirectPageVectorStore slot_dir_hits > 0 & PQ8 codebook reload
 */
public class Phase3DirectPageAndPq8Test {

    private static float[] makeClustered(Random rng, float[] center, float noise) {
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

    private static String querySingleString(Connection conn, String sql) throws SQLException {
        try (Statement st = conn.createStatement();
                ResultSet rs = st.executeQuery(sql)) {
            if (!rs.next()) {
                throw new AssertionError("Expected 1 row from: " + sql);
            }
            return rs.getString(1);
        }
    }

    private static long queryJsonLong(Connection conn, String statsCall, String path) throws SQLException {
        String s = querySingleString(conn, "SELECT JSON_EXTRACT(" + statsCall + ", '" + path + "')");
        return Long.parseLong(s.trim());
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

    private static float[][] generateSeed128() {
        Random rng = new Random(9090L);
        float[][] centroids = new float[12][128];
        for (int c = 0; c < 12; c++) {
            double n2 = 0.0;
            for (int j = 0; j < 128; j++) {
                centroids[c][j] = (float) rng.nextGaussian();
                n2 += centroids[c][j] * centroids[c][j];
            }
            double inv = 1.0 / Math.sqrt(n2);
            for (int j = 0; j < 128; j++) {
                centroids[c][j] = (float) (centroids[c][j] * inv);
            }
        }
        float[][] vecs = new float[300][];
        for (int i = 0; i < 300; i++) {
            vecs[i] = makeClustered(rng, centroids[i % 12], 0.035f);
        }
        return vecs;
    }

    private static void runBuildAndDmlPhase(String url) throws Exception {
        float[][] vecs = generateSeed128();
        try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
            conn.setAutoCommit(true);

            System.out.println("=== [1/4] Creating STORAGE='DIRECT_PAGE' + QUANTIZATION='PQ8' Indexes (128D & 1536D OOS) ===");
            try (Statement st = conn.createStatement()) {
                st.execute("CREATE TABLE v2_pq8_128 (id INT PRIMARY KEY, emb VECTOR(128))");
                st.execute("CREATE TABLE v2_pq8_1536 (id INT PRIMARY KEY, emb VECTOR(1536))");
            }

            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO v2_pq8_128 VALUES (?, ?)")) {
                for (int i = 0; i < vecs.length; i++) {
                    ps.setInt(1, i);
                    ps.setObject(2, new CUBRIDVector(vecs[i]));
                    ps.addBatch();
                }
                ps.executeBatch();
            }

            float[] base1536 = new float[1536];
            base1536[0] = 1.0f;
            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO v2_pq8_1536 VALUES (?, ?)")) {
                for (int i = 0; i < 48; i++) {
                    float[] v = new float[1536];
                    v[i % 16] = 1.0f;
                    v[(i + 1) % 16] = (i / 16) * 0.04f;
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
                st.execute("CREATE VECTOR INDEX idx_v2_pq8_128 ON v2_pq8_128 (emb) "
                        + "WITH (TYPE='HNSW', DISTANCE='COSINE', STORAGE='DIRECT_PAGE', QUANTIZATION='PQ8', M=16, EF_CONSTRUCTION=64)");
                st.execute("CREATE VECTOR INDEX idx_v2_pq8_1536 ON v2_pq8_1536 (emb) "
                        + "WITH (TYPE='HNSW', DISTANCE='COSINE', STORAGE='DIRECT_PAGE', QUANTIZATION='PQ8', M=16, EF_CONSTRUCTION=64)");
            }

            String st128 = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_v2_pq8_128')");
            String st1536 = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_v2_pq8_1536')");
            System.out.println("  [STATS 128D]  " + st128);
            System.out.println("  [STATS 1536D] " + st1536);

            if (!st128.contains("\"storage_version\":2")
                    || !st128.contains("\"storage_backend\":\"DIRECT_PAGE\"")
                    || !st128.contains("\"quantization\":\"PQ8\"")
                    || !st128.contains("\"pq_subspaces\":32")) {
                throw new AssertionError("128D v2+PQ8 stats mismatch: " + st128);
            }
            if (!st1536.contains("\"storage_version\":2")
                    || !st1536.contains("\"storage_backend\":\"DIRECT_PAGE\"")
                    || !st1536.contains("\"quantization\":\"PQ8\"")
                    || !st1536.contains("\"pq_subspaces\":96")
                    || !st1536.contains("\"pq_compression_ratio\":64.00")) {
                throw new AssertionError("1536D v2+PQ8 stats mismatch: " + st1536);
            }
            long dirEntries = queryJsonLong(conn, "VEC_INDEX_STATS('idx_v2_pq8_128')", "$.slot_dir_entries");
            if (dirEntries < 300) {
                throw new AssertionError("Expected slot_dir_entries >= 300 on DirectPageVectorStore, got " + dirEntries);
            }
            System.out.println("  OK: DirectPageVectorStore (v2) + PQ8 verified (128D=16x, 1536D=64x, slot_dir=" + dirEntries + ").");

            System.out.println("=== [2/4] S_VECTOR_SCAN Recall & SHOW TRACE on v2 + PQ8 ===");
            List<Integer> top128 = queryTopK(conn, "v2_pq8_128", vecs[0], 10, true);
            List<Integer> top1536 = queryTopK(conn, "v2_pq8_1536", base1536, 5, true);
            if (top128.size() != 10 || top128.get(0) != 0) {
                throw new AssertionError("128D PQ8 top hit mismatch: " + top128);
            }
            if (top1536.size() != 5 || top1536.get(0) != 0) {
                throw new AssertionError("1536D PQ8 top hit mismatch: " + top1536);
            }
            System.out.println("  OK: 128D Top-10 #1=" + top128.get(0) + ", 1536D OOS Top-5 #1=" + top1536.get(0) + ".");

            System.out.println("=== [3/4] Incremental DML (INSERT/DELETE) + ALTER VECTOR INDEX REBUILD on v2 + PQ8 ===");
            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO v2_pq8_128 VALUES (?, ?)")) {
                ps.setInt(1, 999);
                ps.setObject(2, new CUBRIDVector(vecs[0]));
                ps.executeUpdate();
            }
            List<Integer> afterIns = queryTopK(conn, "v2_pq8_128", vecs[0], 5, true);
            Set<Integer> insSet = new HashSet<>(afterIns);
            if (!insSet.contains(999) || !insSet.contains(0)) {
                throw new AssertionError("Incremental PQ8 insert 999 missing from top-5: " + afterIns);
            }

            try (Statement st = conn.createStatement()) {
                st.executeUpdate("DELETE FROM v2_pq8_128 WHERE id >= 150 AND id < 300");
                st.execute("ALTER VECTOR INDEX idx_v2_pq8_128 ON v2_pq8_128 REBUILD");
            }
            String afterRebuild = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_v2_pq8_128')");
            System.out.println("  [STATS AFTER REBUILD] " + afterRebuild);
            if (!afterRebuild.contains("\"storage_version\":2")
                    || !afterRebuild.contains("\"live_nodes\":151")
                    || !afterRebuild.contains("\"tombstone_nodes\":0")
                    || !afterRebuild.contains("\"pq_subspaces\":32")) {
                throw new AssertionError("Post-rebuild v2+PQ8 stats mismatch: " + afterRebuild);
            }
            System.out.println("  OK: Incremental PQ8 INSERT + 50% DELETE + v2 REBUILD passed (151 live, 0 tombstones).");
        }
    }

    private static void runColdRestartVerifyPhase(String url) throws Exception {
        float[][] vecs = generateSeed128();
        try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
            System.out.println("=== [4/4] Cold Restart (vector_cache_size=0) DirectPageVectorStore Slot-Dir + PQ8 Persistence ===");
            List<Integer> topAfterRestart = queryTopK(conn, "v2_pq8_128", vecs[0], 10, true);
            Set<Integer> topSet = new HashSet<>(topAfterRestart);
            if (topAfterRestart.size() != 10 || !topSet.contains(0) || !topSet.contains(999)) {
                throw new AssertionError("Post-cold-restart v2+PQ8 query mismatch: " + topAfterRestart);
            }
            String coldStats = querySingleString(conn, "SELECT VEC_INDEX_STATS('idx_v2_pq8_128')");
            System.out.println("  [COLD-RESTART STATS] " + coldStats);
            long dirHits = queryJsonLong(conn, "VEC_INDEX_STATS('idx_v2_pq8_128')", "$.slot_dir_hits");
            if (!coldStats.contains("\"storage_version\":2")
                    || !coldStats.contains("\"storage_backend\":\"DIRECT_PAGE\"")
                    || !coldStats.contains("\"quantization\":\"PQ8\"")
                    || dirHits <= 0) {
                throw new AssertionError("Expected DirectPageVectorStore slot_dir_hits > 0 after cold restart, got: " + coldStats);
            }
            System.out.println("  OK: Cold restart (cache=0) hit DirectPageVectorStore NodeSlotDirectory directly (slot_dir_hits="
                    + dirHits + ") with persisted PQ8 codebook!");

            try (Statement st = conn.createStatement()) {
                st.execute("DROP TABLE v2_pq8_128");
                st.execute("DROP TABLE v2_pq8_1536");
            }
        }
        System.out.println("=== ALL PHASE 3 DirectPageVectorStore (v2) + PQ8 LIVE E2E TESTS PASSED ===");
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 2) {
            System.err.println("Usage: Phase3DirectPageAndPq8Test <build|cold_verify> <jdbc_url>");
            System.exit(2);
        }
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        if ("build".equals(args[0])) {
            runBuildAndDmlPhase(args[1]);
        } else if ("cold_verify".equals(args[0])) {
            runColdRestartVerifyPhase(args[1]);
        } else {
            throw new IllegalArgumentException("Unknown mode: " + args[0]);
        }
    }
}
