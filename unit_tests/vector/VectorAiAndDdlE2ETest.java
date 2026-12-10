import cubrid.jdbc.driver.CUBRIDVector;
import java.io.PrintWriter;
import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.logging.Logger;
import javax.sql.DataSource;
import org.cubrid.ai.vector.CubridEmbeddingStore;

/**
 * Live E2E verification for:
 *  1) eGovFrame 5.0 / LangChain4j CubridEmbeddingStore (idempotent HNSW index creation, batch upsert,
 *     JSON metadata filtering, delete, update)
 *  2) SHOW TRACE (TEXT + JSON) reporting (vector time, readrows, rows) on S_VECTOR_SCAN
 *  3) TRUNCATE TABLE resetting HNSW aux tables & VectorGraphCache cleanly
 *  4) Standard DROP INDEX idx ON tbl (without VECTOR keyword) + error preservation on missing index
 *  5) ALTER TABLE ... DROP COLUMN cleaning up vector index metadata & aux tables
 */
public class VectorAiAndDdlE2ETest {

    private static final int DIM = 16;

    static class SimpleDataSource implements DataSource {
        private final String url;
        private final String user;
        private final String pass;

        SimpleDataSource(String url, String user, String pass) {
            this.url = url;
            this.user = user;
            this.pass = pass;
        }

        @Override
        public Connection getConnection() throws SQLException {
            return DriverManager.getConnection(url, user, pass);
        }

        @Override
        public Connection getConnection(String u, String p) throws SQLException {
            return DriverManager.getConnection(url, u, p);
        }

        @Override public PrintWriter getLogWriter() { return null; }
        @Override public void setLogWriter(PrintWriter out) {}
        @Override public void setLoginTimeout(int seconds) {}
        @Override public int getLoginTimeout() { return 0; }
        @Override public Logger getParentLogger() { return Logger.getGlobal(); }
        @Override public <T> T unwrap(Class<T> iface) { throw new UnsupportedOperationException(); }
        @Override public boolean isWrapperFor(Class<?> iface) { return false; }
    }

    private static float[] makeUnitVec(int primaryAxis, float delta) {
        float[] v = new float[DIM];
        v[primaryAxis % DIM] = 1.0f;
        v[(primaryAxis + 1) % DIM] = delta;
        double norm = 0.0;
        for (float x : v) {
            norm += x * x;
        }
        norm = Math.sqrt(norm);
        for (int i = 0; i < DIM; i++) {
            v[i] = (float) (v[i] / norm);
        }
        return v;
    }

    private static int countCatalogIndex(Connection conn, String indexName) throws SQLException {
        try (PreparedStatement ps =
                conn.prepareStatement(
                        "SELECT COUNT(*) FROM _cub_vector_indexes WHERE LOWER(index_name) = LOWER(?)")) {
            ps.setString(1, indexName);
            try (ResultSet rs = ps.executeQuery()) {
                return rs.next() ? rs.getInt(1) : 0;
            }
        }
    }

    private static String runTraceQuery(Connection conn, String mode, float[] queryVec, int k)
            throws SQLException {
        try (Statement st = conn.createStatement()) {
            if ("JSON".equalsIgnoreCase(mode)) {
                st.execute("SET TRACE ON OUTPUT JSON");
            } else {
                st.execute("SET TRACE ON OUTPUT TEXT");
            }
        }
        String sql =
                "SELECT id, content, VEC_COSINE_DISTANCE(embedding, ?) AS dist "
                        + "FROM rag_docs WHERE embedding IS NOT NULL ORDER BY dist ASC LIMIT ?";
        int rows = 0;
        try (PreparedStatement ps = conn.prepareStatement(sql)) {
            ps.setObject(1, new CUBRIDVector(queryVec));
            ps.setInt(2, k);
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    rows++;
                }
            }
        }
        if (rows != k) {
            throw new AssertionError("Expected " + k + " rows from traced vector query, got " + rows);
        }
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
        return trace.toString();
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            System.err.println("Usage: VectorAiAndDdlE2ETest <jdbc_url>");
            System.exit(2);
        }
        String url = args[0];
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        DataSource ds = new SimpleDataSource(url, "dba", "");

        System.out.println("=== [1/5] CubridEmbeddingStore Schema + Idempotent HNSW Index ===");
        CubridEmbeddingStore store =
                new CubridEmbeddingStore(
                        ds, "rag_docs", DIM, CubridEmbeddingStore.DistanceType.COSINE, 16, 64, "INT8");
        store.createTableIfNotExists();
        store.createTableIfNotExists(); // Must be idempotent!

        try (Connection conn = ds.getConnection()) {
            int cnt = countCatalogIndex(conn, store.getIndexName());
            if (cnt != 1) {
                throw new AssertionError("Expected 1 vector index entry for " + store.getIndexName() + ", got " + cnt);
            }
            System.out.println("  OK: Table + HNSW index '" + store.getIndexName() + "' created idempotently.");
        }

        System.out.println("=== [2/5] Batch Upsert, Unfiltered & JSON-Filtered S_VECTOR_SCAN, Update/Delete ===");
        String[] depts = {"HR", "ENG", "FIN"};
        List<CubridEmbeddingStore.Entry> batch = new ArrayList<>();
        for (int i = 0; i < 60; i++) {
            String dept = depts[i % 3];
            int axis = i % 3; // HR=axis0, ENG=axis1, FIN=axis2
            float delta = (i / 3) * 0.04f;
            String id = String.format("doc-%02d", i);
            String meta = String.format("{\"dept\":\"%s\",\"seq\":%d}", dept, i);
            batch.add(new CubridEmbeddingStore.Entry(id, makeUnitVec(axis, delta), "Content " + id, meta));
        }
        store.addAll(batch);

        // Overwrite doc-00 via ON DUPLICATE KEY UPDATE
        store.add("doc-00", makeUnitVec(0, 0.0f), "Updated HR Policy v2", "{\"dept\":\"HR\",\"seq\":0}");

        // Unfiltered search near axis 0 -> doc-00 must be #1 with updated text
        List<CubridEmbeddingStore.Match> hrHits = store.findRelevant(makeUnitVec(0, 0.0f), 5, 0.5);
        if (hrHits.size() != 5 || !"doc-00".equals(hrHits.get(0).id())
                || !"Updated HR Policy v2".equals(hrHits.get(0).text())) {
            throw new AssertionError("Unexpected unfiltered top hit: " + hrHits);
        }
        System.out.printf("  OK: Unfiltered Top-5 #1=%s (score=%.6f, text='%s')%n",
                hrHits.get(0).id(), hrHits.get(0).score(), hrHits.get(0).text());

        // JSON Metadata filtered search (dept = FIN, query near axis 2)
        List<CubridEmbeddingStore.Match> finHits =
                store.findRelevant(makeUnitVec(2, 0.0f), 5, 0.5, Collections.<String, Object>singletonMap("dept", "FIN"));
        if (finHits.size() != 5) {
            throw new AssertionError("Expected 5 FIN filtered hits, got " + finHits.size());
        }
        for (CubridEmbeddingStore.Match m : finHits) {
            if (m.metadataJson() == null || !m.metadataJson().contains("\"FIN\"")) {
                throw new AssertionError("Non-FIN document leaked into filtered search: " + m);
            }
        }
        if (!"doc-02".equals(finHits.get(0).id())) {
            throw new AssertionError("Expected doc-02 as top FIN hit, got " + finHits.get(0).id());
        }
        System.out.printf("  OK: JSON-filtered Top-5 (dept=FIN) #1=%s (score=%.6f)%n",
                finHits.get(0).id(), finHits.get(0).score());

        // Delete doc-00 and verify it disappears from S_VECTOR_SCAN
        store.remove("doc-00");
        List<CubridEmbeddingStore.Match> afterDel = store.findRelevant(makeUnitVec(0, 0.0f), 5, 0.5);
        for (CubridEmbeddingStore.Match m : afterDel) {
            if ("doc-00".equals(m.id())) {
                throw new AssertionError("Deleted doc-00 still appeared in search results!");
            }
        }
        System.out.println("  OK: remove('doc-00') cleanly excluded from HNSW search.");

        System.out.println("=== [3/5] SHOW TRACE (TEXT + JSON) S_VECTOR_SCAN Verification ===");
        try (Connection conn = ds.getConnection()) {
            String textTrace = runTraceQuery(conn, "TEXT", makeUnitVec(1, 0.0f), 5);
            System.out.println("  [TEXT TRACE]\n" + textTrace.trim());
            if (!textTrace.contains("(vector ") || !textTrace.contains("readrows:") || !textTrace.contains("rows:")) {
                throw new AssertionError("TEXT SHOW TRACE missing vector scan metrics: " + textTrace);
            }
            String jsonTrace = runTraceQuery(conn, "JSON", makeUnitVec(1, 0.0f), 5);
            if (!jsonTrace.contains("\"vector\"") || !jsonTrace.contains("\"readrows\"") || !jsonTrace.contains("\"rows\"")) {
                throw new AssertionError("JSON SHOW TRACE missing vector scan metrics: " + jsonTrace);
            }
            System.out.println("  OK: Both TEXT and JSON SHOW TRACE report S_VECTOR_SCAN (vector, readrows, rows).");
        }

        System.out.println("=== [4/5] TRUNCATE TABLE Vector Index Reset + Re-Insert ===");
        store.truncate();
        List<CubridEmbeddingStore.Match> afterTrunc = store.findRelevant(makeUnitVec(0, 0.0f), 5, 0.0);
        if (!afterTrunc.isEmpty()) {
            throw new AssertionError("Expected 0 rows after TRUNCATE TABLE, got " + afterTrunc.size());
        }
        for (int i = 0; i < 6; i++) {
            store.add("fresh-" + i, makeUnitVec(4, i * 0.05f), "Post-Truncate Doc " + i, "{\"dept\":\"OPS\"}");
        }
        List<CubridEmbeddingStore.Match> afterReins = store.findRelevant(makeUnitVec(4, 0.0f), 5, 0.5);
        if (afterReins.size() != 5 || !"fresh-0".equals(afterReins.get(0).id())) {
            throw new AssertionError("Post-truncate search failed: " + afterReins);
        }
        try (Connection conn = ds.getConnection()) {
            String postTruncTrace = runTraceQuery(conn, "TEXT", makeUnitVec(4, 0.0f), 5);
            if (!postTruncTrace.contains("(vector ")) {
                throw new AssertionError("Expected S_VECTOR_SCAN after TRUNCATE + re-insert: " + postTruncTrace);
            }
        }
        System.out.println("  OK: TRUNCATE TABLE cleared stale HNSW graph & cache; post-truncate S_VECTOR_SCAN passed.");

        System.out.println("=== [5/5] Standard DROP INDEX (without VECTOR) + ALTER TABLE DROP COLUMN ===");
        try (Connection conn = ds.getConnection();
                Statement st = conn.createStatement()) {
            // 5a: Missing index must still raise SQLException (error stack preserved!)
            boolean missingThrew = false;
            try {
                st.execute("DROP INDEX no_such_idx_999 ON rag_docs");
            } catch (SQLException expected) {
                missingThrew = true;
                System.out.println("  OK: Missing index DROP INDEX preserved error: " + expected.getMessage().trim());
            }
            if (!missingThrew) {
                throw new AssertionError("DROP INDEX on nonexistent index should have failed!");
            }

            // 5b: Standard `DROP INDEX idx ON tbl` drops vector index cleanly
            st.execute("DROP INDEX " + store.getIndexName() + " ON rag_docs");
            if (countCatalogIndex(conn, store.getIndexName()) != 0) {
                throw new AssertionError("Vector index still present after standard DROP INDEX!");
            }
            System.out.println("  OK: Standard DROP INDEX dropped HNSW vector index cleanly.");

            // 5c: ALTER TABLE DROP COLUMN cleans up vector index on that column
            st.execute("CREATE TABLE alter_vec_t (id INT PRIMARY KEY, emb VECTOR(8), note VARCHAR(32))");
            st.execute("CREATE VECTOR INDEX idx_alter_emb ON alter_vec_t (emb) WITH (TYPE='HNSW', DISTANCE='COSINE')");
            st.execute("INSERT INTO alter_vec_t VALUES (1, VEC_FROM_TEXT('[1,0,0,0,0,0,0,0]'), 'a')");
            if (countCatalogIndex(conn, "idx_alter_emb") != 1) {
                throw new AssertionError("idx_alter_emb not registered before ALTER TABLE");
            }
            st.execute("ALTER TABLE alter_vec_t DROP COLUMN emb");
            if (countCatalogIndex(conn, "idx_alter_emb") != 0) {
                throw new AssertionError("idx_alter_emb orphaned after ALTER TABLE DROP COLUMN!");
            }
            st.execute("DROP TABLE alter_vec_t");
            st.execute("DROP TABLE rag_docs");
            System.out.println("  OK: ALTER TABLE DROP COLUMN cleaned up vector index & aux tables cleanly.");
        }

        System.out.println("=== ALL LIVE AI STORE, SHOW TRACE & DDL HARDENING E2E TESTS PASSED ===");
    }
}
