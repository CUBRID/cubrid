/*
 * Copyright 2008 Search Solution Corporation
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

import java.sql.*;

/* StatementCache <port> <db> loop <n> | ddl <n> | two <n> | auto <n> <port2>
 * The statement cache of a session (CBRD-28482): every mode prepares, executes and closes the same text n times.
 * Prints one result line per mode; exit code 0 either way (the test judges). */
public class StatementCache {
    static String url(String port, String db) {
        return "jdbc:cubrid:127.0.0.1:" + port + ":" + db + ":::?connectTimeout=60";
    }

    static Connection open(String port, String db) throws SQLException {
        return DriverManager.getConnection(url(port, db), "dba", "");
    }

    static void exec(Connection c, String sql) throws SQLException {
        try (Statement st = c.createStatement()) {
            st.execute(sql);
        }
    }
    /* n prepares of one text; returns the sum of the counts it answered and, in cols[0], the last column count */
    static long loop(Connection c, String sql, int n, int[] cols) throws SQLException {
        long sum = 0;
        for (int i = 0; i < n; i++) {
            try (PreparedStatement ps = c.prepareStatement(sql)) {
                ps.setInt(1, i % 3);
                try (ResultSet rs = ps.executeQuery()) {
                    if (cols != null) cols[0] = rs.getMetaData().getColumnCount();
                    while (rs.next()) sum += rs.getInt(1);
                }
            }
        }
        return sum;
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        int n = Integer.parseInt(a[3]);
        try {
            if (a[2].equals("loop")) {
                try (Connection c = open(a[0], a[1])) {
                    System.out.println(
                            "LOOP sum=" + loop(c, "SELECT a FROM m664t WHERE a >= ?", n, null));
                }
            } else if (a[2].equals("ddl")) {
                try (Connection c = open(a[0], a[1]);
                        Connection d = open(a[0], a[1])) {
                    int[] cols = new int[1];
                    long s1 = loop(c, "SELECT * FROM m664d WHERE a >= ?", n, cols);
                    int c1 = cols[0];
                    exec(d, "ALTER TABLE m664d ADD COLUMN b INT");
                    long s2 = loop(c, "SELECT * FROM m664d WHERE a >= ?", n, cols);
                    int c2 = cols[0];
                    exec(d, "ALTER TABLE m664d DROP COLUMN b");
                    long s3 = loop(c, "SELECT * FROM m664d WHERE a >= ?", n, cols);
                    System.out.println(
                            "DDL cols="
                                    + c1
                                    + ","
                                    + c2
                                    + ","
                                    + cols[0]
                                    + " sums="
                                    + s1
                                    + ","
                                    + s2
                                    + ","
                                    + s3);
                }
            } else if (a[2].equals("two")) {
                final String[] res = new String[2];
                Thread[] t = new Thread[2];
                for (int k = 0; k < 2; k++) {
                    final int id = k;
                    t[k] =
                            new Thread(
                                    () -> {
                                        try (Connection c = open(a[0], a[1])) {
                                            long sum = 0;
                                            for (int r = 0; r < 6; r++) {
                                                sum +=
                                                        loop(
                                                                c,
                                                                "SELECT a FROM m664t WHERE a >= ?",
                                                                n / 6,
                                                                null);
                                                if (id == 0) {
                                                    // a statement that changes how later ones
                                                    // compile, in this session only
                                                    exec(c, "CREATE TABLE m664x" + r + " (a INT)");
                                                    exec(c, "DROP TABLE m664x" + r);
                                                }
                                            }
                                            res[id] = "sum=" + sum;
                                        } catch (SQLException e) {
                                            res[id] =
                                                    "ERR="
                                                            + e.getErrorCode()
                                                            + " "
                                                            + e.getMessage().replace('\n', ' ');
                                        }
                                    });
                    t[k].start();
                }
                t[0].join();
                t[1].join();
                System.out.println("TWO " + res[0] + " | " + res[1]);
            } else if (a[2].equals("auto")) {
                /* a[4]: the port of the one-slot KEEP_CONNECTION=AUTO broker */
                try (Connection c = open(a[4], a[1])) {
                    long s1 = loop(c, "SELECT a FROM m664t WHERE a >= ?", n, null);
                    exec(c, "SET @m664v = 7");
                    try (Connection o = open(a[4], a[1])) {
                        // takes the slot: the idle session yields
                        long so = loop(o, "SELECT a FROM m664t WHERE a >= ?", n, null);
                        long s2 =
                                loop(
                                        c,
                                        "SELECT a FROM m664t WHERE a >= ?",
                                        n,
                                        null); /* resumes on another thread */
                        long v;
                        try (Statement st = c.createStatement();
                                ResultSet rs = st.executeQuery("SELECT @m664v")) {
                            rs.next();
                            v = rs.getLong(1);
                        }
                        System.out.println("AUTO sums=" + s1 + "," + so + "," + s2 + " var=" + v);
                    }
                }
            }
        } catch (SQLException e) {
            System.out.println("ERR=" + e.getErrorCode() + " " + e.getMessage().replace('\n', ' '));
        }
    }
}
