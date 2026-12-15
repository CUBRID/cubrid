import java.sql.*;
import java.util.*;

/**
 * WP-09 Multi-Session MVCC Isolation, Savepoint Rollback & Crash Setup Test
 * Verifies Invariant #2 (TxVectorDelta / MVCC isolation) & prepares Invariant #3 (kill -9 crash).
 */
public class WP09MvccAndCrashTest {

    private static List<Integer> topKIds(Connection conn, float[] q, String deptFilter, int k) throws SQLException {
        String sql = (deptFilter == null)
            ? "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM wp09_docs ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT " + k
            : "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM wp09_docs WHERE dept = ? ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT " + k;
        List<Integer> ids = new ArrayList<>();
        try (PreparedStatement ps = conn.prepareStatement(sql)) {
            if (deptFilter == null) {
                ps.setObject(1, q);
                ps.setObject(2, q);
            } else {
                ps.setObject(1, q);
                ps.setString(2, deptFilter);
                ps.setObject(3, q);
            }
            try (ResultSet rs = ps.executeQuery()) {
                while (rs.next()) {
                    ids.add(rs.getInt(1));
                }
            }
        }
        return ids;
    }

    private static void assertTrue(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("ASSERTION FAILED: " + msg);
        }
    }

    public static void main(String[] args) throws Exception {
        String mode = (args.length > 0) ? args[0] : "mvcc";
        String url = (args.length > 1) ? args[1] : "jdbc:cubrid:localhost:39400:wp09db:::?charset=utf-8";
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");

        float[] q = new float[]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};

        if ("mvcc".equals(mode)) {
            try (Connection connA = DriverManager.getConnection(url, "dba", "");
                 Connection connB = DriverManager.getConnection(url, "dba", "")) {
                connA.setAutoCommit(false);
                connB.setAutoCommit(true);

                // Baseline check before uncommitted writes
                List<Integer> baseB = topKIds(connB, q, null, 3);
                System.out.println("[MVCC] Baseline Session B Top-3: " + baseB);
                assertTrue(!baseB.contains(9001) && !baseB.contains(9002), "Baseline must not contain test IDs");

                // 1. Session A inserts uncommitted exact match (id=9001)
                try (PreparedStatement ins = connA.prepareStatement("INSERT INTO wp09_docs VALUES (?, ?, ?)")) {
                    ins.setInt(1, 9001);
                    ins.setString(2, "rare");
                    ins.setObject(3, new float[]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                    ins.executeUpdate();
                }

                // Session A MUST see 9001 (RYOW via TxVectorDelta)
                List<Integer> aAfterIns = topKIds(connA, q, "rare", 3);
                System.out.println("[MVCC] Session A (RYOW uncommitted) Top-3: " + aAfterIns);
                assertTrue(aAfterIns.size() == 3 && aAfterIns.get(0) == 9001,
                    "Session A must see uncommitted id=9001 first, got " + aAfterIns);

                // Session B MUST NOT see 9001 (MVCC + unpolluted VectorGraphCache)
                List<Integer> bDuringUncommitted = topKIds(connB, q, "rare", 3);
                System.out.println("[MVCC] Session B (concurrent reader) Top-3: " + bDuringUncommitted);
                assertTrue(!bDuringUncommitted.contains(9001),
                    "Session B MUST NOT see Session A's uncommitted id=9001, got " + bDuringUncommitted);

                // 2. Savepoint test: insert 9002 after SAVEPOINT sp1, then ROLLBACK TO SAVEPOINT sp1
                try (Statement st = connA.createStatement()) {
                    st.execute("SAVEPOINT sp1");
                }
                try (PreparedStatement ins = connA.prepareStatement("INSERT INTO wp09_docs VALUES (?, ?, ?)")) {
                    ins.setInt(1, 9002);
                    ins.setString(2, "rare");
                    ins.setObject(3, new float[]{0.9999f, 0.001f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                    ins.executeUpdate();
                }
                List<Integer> aAfterSp = topKIds(connA, q, "rare", 3);
                System.out.println("[MVCC] Session A after sp1 insert Top-3: " + aAfterSp);
                assertTrue(aAfterSp.contains(9001) && aAfterSp.contains(9002),
                    "Session A must see both 9001 and 9002 before savepoint rollback, got " + aAfterSp);

                try (Statement st = connA.createStatement()) {
                    st.execute("ROLLBACK TO SAVEPOINT sp1");
                }
                List<Integer> aAfterSpRb = topKIds(connA, q, "rare", 3);
                System.out.println("[MVCC] Session A after ROLLBACK TO sp1 Top-3: " + aAfterSpRb);
                assertTrue(aAfterSpRb.contains(9001) && !aAfterSpRb.contains(9002),
                    "After savepoint rollback, Session A must see 9001 but NOT 9002, got " + aAfterSpRb);

                // 3. Full ROLLBACK -> neither A nor B may see 9001 or 9002
                connA.rollback();
                List<Integer> aAfterRb = topKIds(connA, q, "rare", 3);
                List<Integer> bAfterRb = topKIds(connB, q, "rare", 3);
                System.out.println("[MVCC] After full ROLLBACK -> A=" + aAfterRb + ", B=" + bAfterRb);
                assertTrue(!aAfterRb.contains(9001) && !aAfterRb.contains(9002), "No ghost nodes in A after rollback");
                assertTrue(!bAfterRb.contains(9001) && !bAfterRb.contains(9002), "No ghost nodes in B after rollback");

                // 4. COMMIT visibility -> Session A commits id=9003, Session B immediately sees it
                try (PreparedStatement ins = connA.prepareStatement("INSERT INTO wp09_docs VALUES (?, ?, ?)")) {
                    ins.setInt(1, 9003);
                    ins.setString(2, "rare");
                    ins.setObject(3, new float[]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                    ins.executeUpdate();
                }
                connA.commit();
                List<Integer> bAfterCommit = topKIds(connB, q, "rare", 3);
                System.out.println("[MVCC] Session B after A commits 9003 Top-3: " + bAfterCommit);
                assertTrue(bAfterCommit.size() == 3 && bAfterCommit.get(0) == 9003,
                    "Session B must see committed id=9003 first, got " + bAfterCommit);

                System.out.println("WP-09 MVCC & SAVEPOINT ISOLATION TEST PASSED!");
            }
        } else if ("hold_uncommitted".equals(mode)) {
            // Insert committed id=8001, then open uncommitted id=8002 and sleep so shell can kill -9 cub_server
            try (Connection c1 = DriverManager.getConnection(url, "dba", "");
                 Connection c2 = DriverManager.getConnection(url, "dba", "")) {
                c1.setAutoCommit(true);
                try (PreparedStatement ins = c1.prepareStatement("INSERT INTO wp09_docs VALUES (?, ?, ?)")) {
                    ins.setInt(1, 8001);
                    ins.setString(2, "crash_ok");
                    ins.setObject(3, new float[]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                    ins.executeUpdate();
                }
                c2.setAutoCommit(false);
                try (PreparedStatement ins = c2.prepareStatement("INSERT INTO wp09_docs VALUES (?, ?, ?)")) {
                    ins.setInt(1, 8002);
                    ins.setString(2, "crash_ok");
                    ins.setObject(3, new float[]{0.9999f, 0.001f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
                    ins.executeUpdate();
                }
                System.out.println("READY_FOR_KILL9");
                System.out.flush();
                Thread.sleep(15000);
            } catch (Exception ignored) {
                // Expected disconnect when cub_server is killed with SIGKILL
            }
        } else if ("verify_post_crash".equals(mode)) {
            try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
                List<Integer> res = topKIds(conn, q, "crash_ok", 5);
                System.out.println("[CRASH-RECOVERY] Post kill -9 S_VECTOR_SCAN (dept='crash_ok'): " + res);
                assertTrue(res.contains(8001), "Committed id=8001 MUST survive kill -9 crash recovery, got " + res);
                assertTrue(!res.contains(8002), "Uncommitted id=8002 MUST be rolled back after kill -9, got " + res);
                assertTrue(res.size() == 1, "Expected exactly 1 crash_ok row, got " + res);
                System.out.println("WP-09 KILL-9 CRASH RECOVERY VERIFICATION PASSED!");
            }
        }
    }
}
