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
import java.util.*;

/* RequestPath <port> <db> <group>: result first page, request body buffer, bind values, empty
 * hash-table clear on commit, and class representation cache (#683). Groups:
 *   setup    creates and populates the fixture tables
 *   results  c1..c5, c11 (keyed lookup, multi-page forward/scroll, empty, 7 interleaved, keys, holdable)
 *   buffers  c6..c8, c12 (request body buffer sizes, 20 mixed binds, changing/batch/var binds, routine args)
 *   txddl    c9..c10 (RO/RW commits, unique dup, rollback, concurrent DDL/index between statements) */
public class RequestPath {
    static String url;

    static Connection con() throws Exception {
        return DriverManager.getConnection(url, "dba", "");
    }

    static long h(long acc, String s) {
        return acc * 1000003L + (s == null ? -7 : s.hashCode());
    }

    static String rep(String s, int n) {
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < n; i++) b.append(s);
        return b.toString();
    }

    static void obs(String c, String s) {
        System.out.println("OBS " + c + ": " + s);
    }

    static void setup() throws Exception {
        try (Connection c = con();
                Statement st = c.createStatement()) {
            for (String t : new String[] {"o683w", "o683k", "o683u", "o683d", "o683b"})
                st.execute("DROP TABLE IF EXISTS " + t);
            st.execute(
                    "CREATE TABLE o683w (id INT PRIMARY KEY, s VARCHAR(400), n NUMERIC(20,4), d DATETIME, b"
                            + " BIT VARYING(64))");
            st.execute("CREATE TABLE o683k (id INT AUTO_INCREMENT PRIMARY KEY, s VARCHAR(100))");
            st.execute("CREATE TABLE o683u (id INT PRIMARY KEY, u VARCHAR(40) UNIQUE, v INT)");
            st.execute("CREATE TABLE o683d (id INT PRIMARY KEY, a INT)");
            st.execute("CREATE TABLE o683b (id INT PRIMARY KEY, s STRING)");
            c.setAutoCommit(false);
            try (PreparedStatement p =
                    c.prepareStatement("INSERT INTO o683w VALUES (?, ?, ?, ?, ?)")) {
                for (int i = 0; i < 6000; i++) {
                    p.setInt(1, i);
                    p.setString(2, rep("r" + i + "-", 30));
                    p.setBigDecimal(3, new java.math.BigDecimal(i + ".25"));
                    p.setTimestamp(4, Timestamp.valueOf("2026-01-01 00:00:00"));
                    p.setBytes(5, new byte[] {(byte) i, 1, 2});
                    p.addBatch();
                    if (i % 500 == 499) p.executeBatch();
                }
                p.executeBatch();
            }
            st.execute("INSERT INTO o683d VALUES (1, 10), (2, 20)");
            c.commit();
        }
    }

    static void results() throws Exception {
        // c1: one-row results by key, string bind compared in the predicate
        try (Connection c = con();
                PreparedStatement p =
                        c.prepareStatement("SELECT id, s FROM o683w WHERE id = ? AND s = ?")) {
            long acc = 0;
            int rows = 0;
            for (int i = 0; i < 300; i++) {
                int k = (i * 37) % 6000;
                p.setInt(1, k);
                p.setString(2, rep("r" + k + "-", 30));
                try (ResultSet r = p.executeQuery()) {
                    while (r.next()) {
                        rows++;
                        acc = h(acc + r.getInt(1), r.getString(2));
                    }
                }
            }
            obs("c1", "rows=" + rows + " hash=" + acc);
        }

        // c2: a result of many pages, forward; then scrolled back to the first page and to the last
        try (Connection c = con()) {
            long acc = 0;
            int rows = 0;
            try (Statement st = c.createStatement();
                    ResultSet r = st.executeQuery("SELECT id, s, n, d, b FROM o683w ORDER BY id")) {
                while (r.next()) {
                    rows++;
                    acc =
                            h(
                                    h(acc + r.getInt(1), r.getString(2)),
                                    r.getString(3)
                                            + r.getTimestamp(4)
                                            + Arrays.toString(r.getBytes(5)));
                }
            }
            obs("c2 forward", "rows=" + rows + " hash=" + acc);
            try (Statement st =
                            c.createStatement(
                                    ResultSet.TYPE_SCROLL_INSENSITIVE, ResultSet.CONCUR_READ_ONLY);
                    ResultSet r = st.executeQuery("SELECT id, s FROM o683w ORDER BY id")) {
                StringBuilder b = new StringBuilder();
                r.next();
                b.append(r.getInt(1));
                r.absolute(5000);
                b.append(',').append(r.getInt(1));
                r.first();
                b.append(',').append(r.getInt(1));
                r.last();
                b.append(',').append(r.getInt(1));
                r.previous();
                b.append(',').append(r.getInt(1));
                r.absolute(2);
                b.append(',').append(r.getString(2).length());
                r.afterLast();
                b.append(',').append(r.previous() ? r.getInt(1) : -1);
                r.beforeFirst();
                b.append(',').append(r.next() ? r.getInt(1) : -1);
                obs("c2 scroll", b.toString());
            }
        }

        // c3: empty results
        try (Connection c = con();
                PreparedStatement p = c.prepareStatement("SELECT id, s FROM o683w WHERE id = ?")) {
            int rows = 0;
            for (int i = 0; i < 50; i++) {
                p.setInt(1, -1 - i);
                try (ResultSet r = p.executeQuery()) {
                    while (r.next()) rows++;
                }
            }
            obs("c3", "rows=" + rows);
        }

        // c4: seven results open at once, read in turns, closed in another order
        try (Connection c = con()) {
            PreparedStatement[] ps = new PreparedStatement[7];
            ResultSet[] rs = new ResultSet[7];
            long acc = 0;
            for (int round = 0; round < 3; round++) {
                for (int i = 0; i < 7; i++) {
                    ps[i] =
                            c.prepareStatement(
                                    "SELECT id, s FROM o683w WHERE id BETWEEN ? AND ? ORDER BY id");
                    ps[i].setInt(1, i * 100);
                    ps[i].setInt(2, i * 100 + (i == 3 ? 900 : 4));
                    rs[i] = ps[i].executeQuery();
                }
                boolean more = true;
                while (more) {
                    more = false;
                    for (int i = 0; i < 7; i++)
                        if (rs[i].next()) {
                            more = true;
                            acc = h(acc + rs[i].getInt(1), rs[i].getString(2));
                        }
                }
                for (int i : new int[] {4, 0, 6, 2, 5, 1, 3}) {
                    rs[i].close();
                    ps[i].close();
                }
            }
            obs("c4", "hash=" + acc);
        }

        // c5: generated key of an autocommit insert read after the statement's query ended
        try (Connection c = con();
                PreparedStatement p =
                        c.prepareStatement(
                                "INSERT INTO o683k (s) VALUES (?)",
                                Statement.RETURN_GENERATED_KEYS)) {
            StringBuilder b = new StringBuilder();
            for (int i = 0; i < 5; i++) {
                p.setString(1, "k" + i);
                p.executeUpdate();
                try (ResultSet r = p.getGeneratedKeys()) {
                    while (r.next()) b.append(r.getInt(1)).append(' ');
                }
            }
            try (Statement st = c.createStatement();
                    ResultSet r = st.executeQuery("SELECT COUNT(*), MAX(id), MAX(s) FROM o683k")) {
                r.next();
                b.append("| ")
                        .append(r.getInt(1))
                        .append(' ')
                        .append(r.getInt(2))
                        .append(' ')
                        .append(r.getString(3));
            }
            obs("c5", b.toString());
        }

        // c11: a holdable result of many pages read across commits
        try (Connection c = con()) {
            c.setAutoCommit(false);
            c.setHoldability(ResultSet.HOLD_CURSORS_OVER_COMMIT);
            long acc = 0;
            int rows = 0;
            try (Statement st = c.createStatement();
                    ResultSet r =
                            st.executeQuery(
                                    "SELECT id, s FROM o683w WHERE id < 3000 ORDER BY id")) {
                while (r.next()) {
                    rows++;
                    acc = h(acc + r.getInt(1), r.getString(2));
                    if (rows % 700 == 0) c.commit();
                }
            }
            c.commit();
            obs("c11", "rows=" + rows + " hash=" + acc);
        }
    }

    static void buffers() throws Exception {
        // c6: request bodies around and over the kept buffer's limit, small ones in between
        try (Connection c = con();
                PreparedStatement ins = c.prepareStatement("INSERT INTO o683b VALUES (?, ?)");
                PreparedStatement sel =
                        c.prepareStatement("SELECT LENGTH(s), s FROM o683b WHERE id = ?")) {
            StringBuilder b = new StringBuilder();
            int id = 0;
            for (int len : new int[] {10, 1000, 65000, 65536, 70000, 12, 300000, 2000, 65530, 1}) {
                String v = rep("x" + (char) ('a' + id), len / 2 + 1).substring(0, len);
                ins.setInt(1, id);
                ins.setString(2, v);
                ins.executeUpdate();
                sel.setInt(1, id);
                try (ResultSet r = sel.executeQuery()) {
                    r.next();
                    b.append(r.getInt(1)).append(':').append(r.getString(2).equals(v)).append(' ');
                }
                id++;
            }
            obs("c6", b.toString().trim());
        }

        // c7: twenty binds of mixed types, NULLs and strings a client composes
        try (Connection c = con()) {
            StringBuilder q = new StringBuilder("SELECT ");
            for (int i = 0; i < 20; i++) q.append(i == 0 ? "" : ", ").append("?");
            try (PreparedStatement p = c.prepareStatement(q.toString())) {
                int matched = 0;
                for (int round = 0; round < 3; round++) {
                    for (int i = 1; i <= 20; i++) {
                        switch (i % 7) {
                            case 0:
                                p.setNull(i, Types.VARCHAR);
                                break;
                            case 1:
                                p.setString(i, "s" + round + "-" + i + "-e\u0301\ud55c\uae00");
                                break;
                            case 2:
                                p.setInt(i, round * 100 + i);
                                break;
                            case 3:
                                p.setBigDecimal(i, new java.math.BigDecimal("12345678901234.5678"));
                                break;
                            case 4:
                                p.setTimestamp(i, Timestamp.valueOf("2026-12-07 13:00:0" + round));
                                break;
                            case 5:
                                p.setBytes(i, new byte[] {(byte) i, (byte) round});
                                break;
                            default:
                                p.setString(i, "");
                        }
                    }
                    try (ResultSet r = p.executeQuery()) {
                        r.next();
                        for (int i = 1; i <= 20; i++) {
                            boolean ok;
                            switch (i % 7) {
                                case 0:
                                    ok = r.getObject(i) == null;
                                    break;
                                case 1:
                                    ok =
                                            ("s" + round + "-" + i + "-e\u0301\ud55c\uae00")
                                                    .equals(r.getString(i));
                                    break;
                                case 2:
                                    ok = r.getInt(i) == round * 100 + i;
                                    break;
                                case 3:
                                    ok = "12345678901234.5678".equals(r.getString(i));
                                    break;
                                case 4:
                                    ok =
                                            Timestamp.valueOf("2026-12-07 13:00:0" + round)
                                                    .equals(r.getTimestamp(i));
                                    break;
                                case 5:
                                    ok =
                                            Arrays.equals(
                                                    new byte[] {(byte) i, (byte) round},
                                                    r.getBytes(i));
                                    break;
                                default:
                                    ok = "".equals(r.getString(i));
                            }
                            if (ok) matched++;
                        }
                    }
                }
                obs("c7", "matched=" + matched + "/60");
            }
        }

        // c8: changing string binds, batch of string binds, session var keeping string bind
        try (Connection c = con()) {
            StringBuilder b = new StringBuilder();
            try (PreparedStatement p =
                    c.prepareStatement("SELECT CONCAT(?, '|', ?) FROM db_root")) {
                for (String v : new String[] {"aaa", "bbbbbbbbbbbbbbbb", "c", rep("d", 500)}) {
                    p.setString(1, v);
                    p.setString(2, v + v);
                    try (ResultSet r = p.executeQuery()) {
                        r.next();
                        b.append(r.getString(1).hashCode()).append(' ');
                    }
                }
            }
            try (PreparedStatement p = c.prepareStatement("SET @o683v = ?")) {
                p.setString(1, "kept-" + rep("z", 100));
                p.execute();
            }
            try (PreparedStatement p = c.prepareStatement("INSERT INTO o683b VALUES (?, ?)")) {
                for (int i = 100; i < 140; i++) {
                    p.setInt(1, i);
                    p.setString(2, "batch" + i);
                    p.addBatch();
                }
                b.append("| batch=").append(p.executeBatch().length);
            }
            try (Statement st = c.createStatement();
                    ResultSet r =
                            st.executeQuery(
                                    "SELECT @o683v, (SELECT COUNT(*) FROM o683b WHERE s LIKE 'batch%'), (SELECT"
                                            + " MAX(s) FROM o683b WHERE id >= 100)")) {
                r.next();
                b.append(" var=")
                        .append(r.getString(1).hashCode())
                        .append(" n=")
                        .append(r.getInt(2))
                        .append(' ')
                        .append(r.getString(3));
            }
            obs("c8", b.toString());
        }

        // c12: string arguments of a routine call
        try (Connection c = con();
                Statement st = c.createStatement()) {
            st.execute(
                    "CREATE OR REPLACE FUNCTION o683f (s VARCHAR, n INT) RETURN VARCHAR AS BEGIN RETURN s ||"
                            + " '#' || n; END;");
            StringBuilder b = new StringBuilder();
            try (CallableStatement cs = c.prepareCall("? = CALL o683f(?, ?)")) {
                for (int i = 0; i < 3; i++) {
                    cs.registerOutParameter(1, Types.VARCHAR);
                    cs.setString(2, rep("arg" + i, 20 * (i + 1)));
                    cs.setInt(3, i);
                    cs.execute();
                    b.append(cs.getString(1).hashCode()).append(' ');
                }
            }
            try (PreparedStatement p = c.prepareStatement("SELECT o683f(?, ?) FROM db_root")) {
                p.setString(1, "inline");
                p.setInt(2, 9);
                try (ResultSet r = p.executeQuery()) {
                    r.next();
                    b.append(r.getString(1));
                }
            }
            obs("c12", b.toString());
        }
    }

    static void txddl() throws Exception {
        // c9: commits of read-only and writing transactions; a unique violation; a rollback
        try (Connection c = con()) {
            c.setAutoCommit(false);
            StringBuilder b = new StringBuilder();
            try (PreparedStatement sel = c.prepareStatement("SELECT COUNT(*) FROM o683u");
                    PreparedStatement ins =
                            c.prepareStatement("INSERT INTO o683u VALUES (?, ?, ?)");
                    PreparedStatement upd =
                            c.prepareStatement("UPDATE o683u SET u = ? WHERE id = ?")) {
                for (int i = 0; i < 20; i++) {
                    try (ResultSet r = sel.executeQuery()) {
                        r.next();
                    }
                    c.commit();
                }
                for (int i = 0; i < 100; i++) {
                    ins.setInt(1, i);
                    ins.setString(2, "u" + i);
                    ins.setInt(3, i);
                    ins.executeUpdate();
                }
                c.commit();
                try (ResultSet r = sel.executeQuery()) {
                    r.next();
                    b.append(r.getInt(1));
                }
                c.commit();
                try {
                    ins.setInt(1, 1000);
                    ins.setString(2, "u5");
                    ins.setInt(3, 0);
                    ins.executeUpdate();
                    b.append(" dup=accepted");
                } catch (SQLException e) {
                    b.append(" dup=").append(e.getErrorCode());
                }
                c.rollback();
                for (int i = 100; i < 150; i++) {
                    ins.setInt(1, i);
                    ins.setString(2, "u" + i);
                    ins.setInt(3, i);
                    ins.executeUpdate();
                }
                c.rollback();
                try (ResultSet r = sel.executeQuery()) {
                    r.next();
                    b.append(" after-rollback=").append(r.getInt(1));
                }
                c.commit();
                upd.setString(1, "u7");
                upd.setInt(2, 8);
                try {
                    upd.executeUpdate();
                    c.commit();
                    b.append(" upd-dup=accepted");
                } catch (SQLException e) {
                    b.append(" upd-dup=").append(e.getErrorCode());
                    c.rollback();
                }
                for (int i = 0; i < 100; i++) {
                    upd.setString(1, "w" + i);
                    upd.setInt(2, i);
                    upd.executeUpdate();
                }
                c.commit();
                try (Statement st = c.createStatement();
                        ResultSet r =
                                st.executeQuery(
                                        "SELECT COUNT(*), COUNT(DISTINCT u), MIN(u), MAX(u) FROM o683u")) {
                    r.next();
                    b.append(" final=")
                            .append(r.getInt(1))
                            .append('/')
                            .append(r.getInt(2))
                            .append(' ')
                            .append(r.getString(3))
                            .append(' ')
                            .append(r.getString(4));
                }
                c.commit();
            }
            obs("c9", b.toString());
        }

        // c10: another session changes the table between this session's statements
        try (Connection c1 = con();
                Connection c2 = con();
                Statement s1 = c1.createStatement();
                Statement s2 = c2.createStatement()) {
            StringBuilder b = new StringBuilder();
            for (int round = 0; round < 3; round++) {
                try (ResultSet r = s1.executeQuery("SELECT * FROM o683d ORDER BY id")) {
                    int n = r.getMetaData().getColumnCount();
                    long acc = 0;
                    while (r.next()) for (int i = 1; i <= n; i++) acc = h(acc, r.getString(i));
                    b.append(n).append(':').append(acc).append(' ');
                }
                s2.execute(
                        "ALTER TABLE o683d ADD COLUMN c"
                                + round
                                + " VARCHAR(10) DEFAULT 'd"
                                + round
                                + "'");
                s2.execute(
                        "INSERT INTO o683d (id, a) VALUES (" + (10 + round) + ", " + round + ")");
                s2.execute("CREATE INDEX i683d" + round + " ON o683d (a, c" + round + ")");
            }
            try (ResultSet r =
                    s1.executeQuery(
                            "SELECT /*+ USE_IDX */ COUNT(*), MAX(c2) FROM o683d WHERE a >= 0")) {
                r.next();
                b.append("| ").append(r.getInt(1)).append(' ').append(r.getString(2));
            }
            obs("c10", b.toString());
        }
    }

    public static void main(String[] a) throws Exception {
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        url = "jdbc:cubrid:localhost:" + a[0] + ":" + a[1] + ":::?charSet=utf-8";
        String group = a[2];
        if ("setup".equals(group)) setup();
        else if ("results".equals(group)) results();
        else if ("buffers".equals(group)) buffers();
        else if ("txddl".equals(group)) txddl();
        else throw new IllegalArgumentException("unknown group: " + group);
        System.out.println("DONE");
    }
}
