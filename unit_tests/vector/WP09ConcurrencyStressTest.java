import java.sql.*;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;

/**
 * WP-09 Live Multi-Connection CS_MODE / JDBC Concurrency Stress Test
 * Runs 12 concurrent filtered S_VECTOR_SCAN reader connections + 4 concurrent DML writer connections
 * (INSERT / UPDATE / DELETE / COMMIT / ROLLBACK) against live cub_server + cub_broker.
 */
public class WP09ConcurrencyStressTest {
    public static void main(String[] args) throws Exception {
        String url = (args.length > 0) ? args[0] : "jdbc:cubrid:localhost:39410:wp09stress:::?charset=utf-8";
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");

        final int READERS = 12;
        final int WRITERS = 4;
        final int READ_ITERS = 30;
        final int WRITE_ITERS = 15;

        ExecutorService pool = Executors.newFixedThreadPool(READERS + WRITERS);
        CountDownLatch startGate = new CountDownLatch(1);
        AtomicInteger readOps = new AtomicInteger(0);
        AtomicInteger writeOps = new AtomicInteger(0);
        AtomicInteger errorCount = new AtomicInteger(0);
        AtomicInteger nextId = new AtomicInteger(5000);
        List<Throwable> errors = Collections.synchronizedList(new ArrayList<>());

        List<Future<?>> futures = new ArrayList<>();

        for (int r = 0; r < READERS; r++) {
            final int tid = r;
            futures.add(pool.submit(() -> {
                Random rng = new Random(1000L + tid);
                try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
                    startGate.await();
                    String sql = "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM stress_docs "
                               + "WHERE grp = ? ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT 5";
                    try (PreparedStatement ps = conn.prepareStatement(sql)) {
                        for (int i = 0; i < READ_ITERS; i++) {
                            float[] q = new float[8];
                            for (int d = 0; d < 8; d++) q[d] = rng.nextFloat() * 2f - 1f;
                            q[0] += 0.5f;
                            String grp = (i % 2 == 0) ? "g0" : "g1";
                            ps.setObject(1, q);
                            ps.setString(2, grp);
                            ps.setObject(3, q);
                            int rows = 0;
                            try (ResultSet rs = ps.executeQuery()) {
                                while (rs.next()) {
                                    double dist = rs.getDouble(2);
                                    if (Double.isNaN(dist) || Double.isInfinite(dist)) {
                                        throw new AssertionError("Invalid distance: " + dist);
                                    }
                                    rows++;
                                }
                            }
                            if (rows != 5) {
                                throw new AssertionError("Expected 5 rows from Iterative S_VECTOR_SCAN, got " + rows);
                            }
                            readOps.incrementAndGet();
                        }
                    }
                } catch (Throwable t) {
                    errorCount.incrementAndGet();
                    errors.add(t);
                }
            }));
        }

        for (int w = 0; w < WRITERS; w++) {
            final int tid = w;
            futures.add(pool.submit(() -> {
                Random rng = new Random(5000L + tid);
                try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
                    conn.setAutoCommit(false);
                    startGate.await();
                    try (PreparedStatement ins = conn.prepareStatement("INSERT INTO stress_docs VALUES (?, ?, ?)");
                         PreparedStatement upd = conn.prepareStatement("UPDATE stress_docs SET grp = ? WHERE id = ?");
                         PreparedStatement del = conn.prepareStatement("DELETE FROM stress_docs WHERE id = ?")) {
                        for (int i = 0; i < WRITE_ITERS; i++) {
                            int id = nextId.incrementAndGet();
                            float[] v = new float[8];
                            for (int d = 0; d < 8; d++) v[d] = rng.nextFloat() * 2f - 1f;
                            v[0] += 0.25f;
                            ins.setInt(1, id);
                            ins.setString(2, (id % 2 == 0) ? "g0" : "g1");
                            ins.setObject(3, v);
                            ins.executeUpdate();

                            if (i % 3 == 0) {
                                conn.rollback();
                            } else {
                                conn.commit();
                                // Non-vector column update (fast-skip path)
                                upd.setString(1, "g2");
                                upd.setInt(2, id);
                                upd.executeUpdate();
                                conn.commit();
                                if (i % 3 == 2) {
                                    del.setInt(1, id);
                                    del.executeUpdate();
                                    conn.commit();
                                }
                            }
                            writeOps.incrementAndGet();
                        }
                    }
                } catch (Throwable t) {
                    errorCount.incrementAndGet();
                    errors.add(t);
                }
            }));
        }

        long t0 = System.nanoTime();
        startGate.countDown();
        for (Future<?> f : futures) {
            f.get(90, TimeUnit.SECONDS);
        }
        pool.shutdown();
        double elapsedMs = (System.nanoTime() - t0) / 1e6;

        System.out.printf("Live CS_MODE/JDBC Stress: elapsed=%.1f ms, readers=%d (%d queries), writers=%d (%d txns), errors=%d%n",
            elapsedMs, READERS, readOps.get(), WRITERS, writeOps.get(), errorCount.get());
        if (!errors.isEmpty()) {
            for (Throwable t : errors) t.printStackTrace();
            System.exit(1);
        }
        System.out.println("WP-09 LIVE MULTI-CONNECTION CS_MODE/JDBC STRESS PASSED!");
    }
}
