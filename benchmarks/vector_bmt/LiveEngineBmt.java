import java.sql.*;
import java.util.*;

/**
 * WP-10 Live CUBRID 11.5 (RelWithDebInfo) End-to-End SQL/CS_MODE BMT
 * Compares Mode C (Sequential SIMD Heap Scan) vs Mode B (S_VECTOR_SCAN Iterative HNSW Scan)
 * for both 128D (N=5,000, unfiltered & 2%/10% filtered) and 1536D OOS (N=1,000).
 */
public class LiveEngineBmt {

    private static float[][] generateClustered(int n, int dim, int clusters, long seed) {
        Random rng = new Random(seed);
        float[][] centroids = new float[clusters][dim];
        for (int c = 0; c < clusters; c++) {
            double n2 = 0;
            for (int d = 0; d < dim; d++) {
                centroids[c][d] = (float) rng.nextGaussian();
                n2 += centroids[c][d] * centroids[c][d];
            }
            float inv = (float) (1.0 / Math.sqrt(n2));
            for (int d = 0; d < dim; d++) centroids[c][d] *= inv;
        }
        float[][] vecs = new float[n][dim];
        double noiseScale = 0.45 / Math.sqrt(dim);
        for (int i = 0; i < n; i++) {
            float[] cen = centroids[i % clusters];
            double n2 = 0;
            for (int d = 0; d < dim; d++) {
                float v = cen[d] + (float) (rng.nextGaussian() * noiseScale);
                vecs[i][d] = v;
                n2 += v * v;
            }
            float inv = (float) (1.0 / Math.sqrt(n2));
            for (int d = 0; d < dim; d++) vecs[i][d] *= inv;
        }
        return vecs;
    }

    private static double pct(List<Double> ms, double p) {
        List<Double> copy = new ArrayList<>(ms);
        Collections.sort(copy);
        int idx = Math.min(copy.size() - 1, (int) Math.floor(p * (copy.size() - 1)));
        return copy.get(idx);
    }

    private static List<List<Integer>> runBenchQueries(Connection conn, String sql, float[][] queries,
                                                       String filterVal, List<Double> outLatMs) throws SQLException {
        List<List<Integer>> results = new ArrayList<>();
        try (PreparedStatement ps = conn.prepareStatement(sql)) {
            // Warmup 3 queries
            for (int w = 0; w < 3; w++) {
                bindAndRun(ps, queries[w % queries.length], filterVal);
            }
            for (float[] q : queries) {
                long t0 = System.nanoTime();
                List<Integer> ids = bindAndRun(ps, q, filterVal);
                long t1 = System.nanoTime();
                outLatMs.add((t1 - t0) / 1e6);
                results.add(ids);
            }
        }
        return results;
    }

    private static List<Integer> bindAndRun(PreparedStatement ps, float[] q, String filterVal) throws SQLException {
        if (filterVal == null) {
            ps.setObject(1, q);
            ps.setObject(2, q);
        } else {
            ps.setObject(1, q);
            ps.setString(2, filterVal);
            ps.setObject(3, q);
        }
        List<Integer> ids = new ArrayList<>();
        try (ResultSet rs = ps.executeQuery()) {
            while (rs.next()) {
                ids.add(rs.getInt(1));
            }
        }
        return ids;
    }

    private static double computeRecall(List<List<Integer>> gt, List<List<Integer>> approx, int k) {
        double sum = 0;
        for (int i = 0; i < gt.size(); i++) {
            Set<Integer> s = new HashSet<>(gt.get(i));
            int hit = 0;
            for (int id : approx.get(i)) {
                if (s.contains(id)) hit++;
            }
            sum += (double) hit / k;
        }
        return sum / gt.size();
    }

    public static void main(String[] args) throws Exception {
        String url = (args.length > 0) ? args[0] : "jdbc:cubrid:localhost:39420:bmtdb:::?charset=utf-8";
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");

        try (Connection conn = DriverManager.getConnection(url, "dba", "")) {
            // === Dataset 1: 5,000 x 128D ===
            final int N1 = 5000, DIM1 = 128, NQ = 30, K = 10;
            float[][] all1 = generateClustered(N1 + NQ, DIM1, 32, 101L);
            float[][] vecs1 = Arrays.copyOfRange(all1, 0, N1);
            float[][] queries1 = Arrays.copyOfRange(all1, N1, N1 + NQ);

            try (Statement st = conn.createStatement()) {
                st.execute("DROP TABLE IF EXISTS bmt_128");
                st.execute("CREATE TABLE bmt_128 (id INT PRIMARY KEY, dept VARCHAR(16), emb VECTOR(128))");
            }
            conn.setAutoCommit(false);
            long tLoad0 = System.nanoTime();
            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO bmt_128 VALUES (?, ?, ?)")) {
                for (int i = 0; i < N1; i++) {
                    String dept = (i % 50 == 0) ? "rare" : ((i % 10 == 0) ? "med" : "common");
                    ps.setInt(1, i + 1);
                    ps.setString(2, dept);
                    ps.setObject(3, vecs1[i]);
                    ps.addBatch();
                    if ((i + 1) % 500 == 0) {
                        ps.executeBatch();
                        conn.commit();
                    }
                }
            }
            conn.setAutoCommit(true);
            double load1Ms = (System.nanoTime() - tLoad0) / 1e6;

            String sqlUnf = "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM bmt_128 ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT " + K;
            String sqlFlt = "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM bmt_128 WHERE dept = ? ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT " + K;

            // Mode C Baseline (Exact Sequential SIMD Scan, no vector index)
            List<Double> seqUnfLat = new ArrayList<>(), seqRareLat = new ArrayList<>(), seqMedLat = new ArrayList<>();
            List<List<Integer>> gtUnf = runBenchQueries(conn, sqlUnf, queries1, null, seqUnfLat);
            List<List<Integer>> gtRare = runBenchQueries(conn, sqlFlt, queries1, "rare", seqRareLat);
            List<List<Integer>> gtMed = runBenchQueries(conn, sqlFlt, queries1, "med", seqMedLat);

            // Build HNSW Vector Index
            long tIdx0 = System.nanoTime();
            try (Statement st = conn.createStatement()) {
                st.execute("CREATE VECTOR INDEX idx_bmt_128 ON bmt_128(emb) WITH (metric='cosine', m=16, ef_construction=64, quantization='int8')");
            }
            double idx1Sec = (System.nanoTime() - tIdx0) / 1e9;

            // Mode B (S_VECTOR_SCAN Iterative HNSW Scan)
            List<Double> vecUnfLat = new ArrayList<>(), vecRareLat = new ArrayList<>(), vecMedLat = new ArrayList<>();
            List<List<Integer>> resUnf = runBenchQueries(conn, sqlUnf, queries1, null, vecUnfLat);
            List<List<Integer>> resRare = runBenchQueries(conn, sqlFlt, queries1, "rare", vecRareLat);
            List<List<Integer>> resMed = runBenchQueries(conn, sqlFlt, queries1, "med", vecMedLat);

            int fullKRare = 0;
            for (List<Integer> r : resRare) if (r.size() == K) fullKRare++;

            System.out.println("=== [3] Live CUBRID 11.5 RelWithDebInfo CS_MODE/JDBC BMT (5,000 x 128D) ===");
            System.out.printf("  JDBC Batch Load: %.1f ms | CREATE VECTOR INDEX (HNSW INT8): %.2f s%n", load1Ms, idx1Sec);
            System.out.printf("  Unfiltered Top-10     : Mode C P50=%6.2fms P95=%6.2fms | S_VECTOR_SCAN P50=%6.2fms P95=%6.2fms (%.2fx) | Recall@10=%.3f%n",
                pct(seqUnfLat, 0.5), pct(seqUnfLat, 0.95), pct(vecUnfLat, 0.5), pct(vecUnfLat, 0.95),
                pct(seqUnfLat, 0.5) / pct(vecUnfLat, 0.5), computeRecall(gtUnf, resUnf, K));
            System.out.printf("  Filtered 10%% (med)    : Mode C P50=%6.2fms P95=%6.2fms | S_VECTOR_SCAN P50=%6.2fms P95=%6.2fms (%.2fx) | Recall@10=%.3f%n",
                pct(seqMedLat, 0.5), pct(seqMedLat, 0.95), pct(vecMedLat, 0.5), pct(vecMedLat, 0.95),
                pct(seqMedLat, 0.5) / pct(vecMedLat, 0.5), computeRecall(gtMed, resMed, K));
            System.out.printf("  Filtered  2%% (rare)   : Mode C P50=%6.2fms P95=%6.2fms | S_VECTOR_SCAN P50=%6.2fms P95=%6.2fms (%.2fx) | Recall@10=%.3f | Full-K=%d/%d%n%n",
                pct(seqRareLat, 0.5), pct(seqRareLat, 0.95), pct(vecRareLat, 0.5), pct(vecRareLat, 0.95),
                pct(seqRareLat, 0.5) / pct(vecRareLat, 0.5), computeRecall(gtRare, resRare, K), fullKRare, NQ);

            // === Dataset 2: 1,000 x 1536D (CUBRID 11.5 OOS Storage!) ===
            final int N2 = 1000, DIM2 = 1536, NQ2 = 20;
            float[][] all2 = generateClustered(N2 + NQ2, DIM2, 16, 303L);
            float[][] vecs2 = Arrays.copyOfRange(all2, 0, N2);
            float[][] queries2 = Arrays.copyOfRange(all2, N2, N2 + NQ2);

            try (Statement st = conn.createStatement()) {
                st.execute("DROP TABLE IF EXISTS bmt_1536");
                st.execute("CREATE TABLE bmt_1536 (id INT PRIMARY KEY, emb VECTOR(1536))");
            }
            conn.setAutoCommit(false);
            long tLoad2 = System.nanoTime();
            try (PreparedStatement ps = conn.prepareStatement("INSERT INTO bmt_1536 VALUES (?, ?)")) {
                for (int i = 0; i < N2; i++) {
                    ps.setInt(1, i + 1);
                    ps.setObject(2, vecs2[i]);
                    ps.addBatch();
                    if ((i + 1) % 200 == 0) {
                        ps.executeBatch();
                        conn.commit();
                    }
                }
            }
            conn.setAutoCommit(true);
            double load2Ms = (System.nanoTime() - tLoad2) / 1e6;

            String sql1536 = "SELECT id, VEC_COSINE_DISTANCE(emb, ?) AS d FROM bmt_1536 ORDER BY VEC_COSINE_DISTANCE(emb, ?) ASC LIMIT " + K;
            List<Double> seq1536Lat = new ArrayList<>();
            List<List<Integer>> gt1536 = runBenchQueries(conn, sql1536, queries2, null, seq1536Lat);

            long tIdx2 = System.nanoTime();
            try (Statement st = conn.createStatement()) {
                st.execute("CREATE VECTOR INDEX idx_bmt_1536 ON bmt_1536(emb) WITH (metric='cosine', m=16, ef_construction=64, quantization='int8')");
            }
            double idx2Sec = (System.nanoTime() - tIdx2) / 1e9;

            List<Double> vec1536Lat = new ArrayList<>();
            List<List<Integer>> res1536 = runBenchQueries(conn, sql1536, queries2, null, vec1536Lat);

            System.out.println("=== [4] Live CUBRID 11.5 RelWithDebInfo OOS BMT (1,000 x 1536D) ===");
            System.out.printf("  JDBC Batch Load (OOS): %.1f ms | CREATE VECTOR INDEX (1536D HNSW INT8): %.2f s%n", load2Ms, idx2Sec);
            System.out.printf("  Unfiltered Top-10    : Mode C (OOS Scan) P50=%6.2fms P95=%6.2fms | S_VECTOR_SCAN P50=%6.2fms P95=%6.2fms (%.2fx) | Recall@10=%.3f%n",
                pct(seq1536Lat, 0.5), pct(seq1536Lat, 0.95), pct(vec1536Lat, 0.5), pct(vec1536Lat, 0.95),
                pct(seq1536Lat, 0.5) / pct(vec1536Lat, 0.5), computeRecall(gt1536, res1536, K));
        }
    }
}
